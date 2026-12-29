#include "ombra/clip_reencode.h"

#include "ombra/av1.h"
#include "ombra/clip_audio_join.h"
#include "ombra/config.h"
#include "ombra/encode_target.h"
#include "ombra/frame_pass.h"
#include "ombra/log.h"
#include "ombra/marker.h"
#include "ombra/mux.h"

#include <windows.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>

#include <winrt/base.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ombra {
namespace {

using winrt::com_ptr;

std::string Hr(const char* what, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
    return buf;
}

// NV12 decoder output -> the encoder's BGRA input, on the GPU: D3D11's video processor, BT.709
// studio range in, full-range RGB out (what capture hands the encoders; they convert back with
// BT.709 limited VUI). Rebuilt if the decoder's surface size changes.
class Nv12ToBgra {
public:
    bool Open(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* output, uint32_t out_w,
              uint32_t out_h, std::string& error) {
        device_ = device;
        output_ = output;
        out_w_ = out_w;
        out_h_ = out_h;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(vdev_.put()))) ||
            FAILED(context->QueryInterface(IID_PPV_ARGS(vctx_.put())))) {
            error = "this GPU's D3D11 device has no video processor";
            return false;
        }
        vctx_.try_as(vctx1_);
        return true;
    }

    // Draws the `src` part of `subresource` of `tex` (NV12, the decoder's surface) into the output,
    // scaled to its size.
    bool Convert(ID3D11Texture2D* tex, UINT subresource, RECT src, std::string& error) {
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        if (!vp_ || desc.Width != in_w_ || desc.Height != in_h_) {
            if (!Build(desc.Width, desc.Height, error)) return false;
        }
        src.right  = (std::min)(src.right, static_cast<LONG>(in_w_));
        src.bottom = (std::min)(src.bottom, static_cast<LONG>(in_h_));
        vctx_->VideoProcessorSetStreamSourceRect(vp_.get(), 0, TRUE, &src);

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.ArraySlice = subresource;
        com_ptr<ID3D11VideoProcessorInputView> in;
        HRESULT hr = vdev_->CreateVideoProcessorInputView(tex, enum_.get(), &ivd, in.put());
        if (FAILED(hr)) { error = Hr("CreateVideoProcessorInputView", hr); return false; }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in.get();
        hr = vctx_->VideoProcessorBlt(vp_.get(), out_view_.get(), 0, 1, &stream);
        if (FAILED(hr)) { error = Hr("VideoProcessorBlt", hr); return false; }
        return true;
    }

private:
    bool Build(uint32_t in_w, uint32_t in_h, std::string& error) {
        vp_ = nullptr;
        enum_ = nullptr;
        out_view_ = nullptr;
        in_w_ = in_w;
        in_h_ = in_h;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = in_w;
        cd.InputHeight = in_h;
        cd.OutputWidth = out_w_;
        cd.OutputHeight = out_h_;
        cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        HRESULT hr = vdev_->CreateVideoProcessorEnumerator(&cd, enum_.put());
        if (FAILED(hr)) { error = Hr("CreateVideoProcessorEnumerator", hr); return false; }
        hr = vdev_->CreateVideoProcessor(enum_.get(), 0, vp_.put());
        if (FAILED(hr)) { error = Hr("CreateVideoProcessor", hr); return false; }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        hr = vdev_->CreateVideoProcessorOutputView(output_, enum_.get(), &ovd, out_view_.put());
        if (FAILED(hr)) { error = Hr("CreateVideoProcessorOutputView", hr); return false; }

        ID3D11VideoProcessor* vp = vp_.get();
        vctx_->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx_->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
        const RECT dst{0, 0, static_cast<LONG>(out_w_), static_cast<LONG>(out_h_)};
        vctx_->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst);
        vctx_->VideoProcessorSetOutputTargetRect(vp, TRUE, &dst);
        if (vctx1_) {
            vctx1_->VideoProcessorSetStreamColorSpace1(vp, 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
            vctx1_->VideoProcessorSetOutputColorSpace1(vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
            in.YCbCr_Matrix = 1;  // BT.709
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            vctx_->VideoProcessorSetStreamColorSpace(vp, 0, &in);
            vctx_->VideoProcessorSetOutputColorSpace(vp, &out);
        }
        return true;
    }

    ID3D11Device*                            device_ = nullptr;
    ID3D11Texture2D*                         output_ = nullptr;
    uint32_t                                 out_w_ = 0, out_h_ = 0, in_w_ = 0, in_h_ = 0;
    com_ptr<ID3D11VideoDevice>               vdev_;
    com_ptr<ID3D11VideoContext>              vctx_;
    com_ptr<ID3D11VideoContext1>             vctx1_;
    com_ptr<ID3D11VideoProcessorEnumerator>  enum_;
    com_ptr<ID3D11VideoProcessor>            vp_;
    com_ptr<ID3D11VideoProcessorOutputView>  out_view_;
};

// Encoded frames go to a scratch file beside the output while the encode runs (a 2-minute clip is
// ~180 MB at 12 Mbps), and the mux reads them back in order.
class Spill {
public:
    explicit Spill(std::wstring path) : path_(std::move(path)) {
        h_ = CreateFileW(path_.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    }
    ~Spill() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    Spill(const Spill&) = delete;
    Spill& operator=(const Spill&) = delete;

    bool Ok() const { return h_ != INVALID_HANDLE_VALUE; }
    uint64_t Size() const { return end_; }
    bool Append(const uint8_t* data, size_t size) {
        DWORD wrote = 0;
        if (!WriteFile(h_, data, static_cast<DWORD>(size), &wrote, nullptr) || wrote != size) return false;
        spans_.push_back({end_, static_cast<uint32_t>(size)});
        end_ += size;
        return true;
    }
    bool Read(size_t i, std::vector<uint8_t>& out) const {
        if (i >= spans_.size()) return false;
        out.resize(spans_[i].size);
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(spans_[i].offset);
        ov.OffsetHigh = static_cast<DWORD>(spans_[i].offset >> 32);
        DWORD got = 0;
        return ReadFile(h_, out.data(), spans_[i].size, &got, &ov) && got == spans_[i].size;
    }

private:
    struct Span { uint64_t offset; uint32_t size; };
    std::wstring      path_;
    HANDLE            h_ = INVALID_HANDLE_VALUE;
    uint64_t          end_ = 0;
    std::vector<Span> spans_;
};

// A decoder that hands back system-memory NV12 (software decode: no DXVA for the codec on this GPU,
// or the reader declined the device): each frame is copied into a staging texture and on to a
// GPU one the video processor reads. Rebuilt when the frame size changes. Call under the device's
// multithread lock.
class Nv12Upload {
public:
    // `frame_w` x `frame_h` is the output type's MF_MT_FRAME_SIZE (may be 1088 for 1080 lines),
    // which places the UV plane; `default_stride` its MF_MT_DEFAULT_STRIDE (0: unknown).
    bool Upload(ID3D11Device* device, ID3D11DeviceContext* context, IMFMediaBuffer* buffer, uint32_t frame_w,
                uint32_t frame_h, int32_t default_stride, std::string& error) {
        if (frame_w == 0 || frame_h == 0 || (frame_w | frame_h) & 1) {
            error = "the decoder's frame size is unusable";
            return false;
        }
        if (!gpu_ || w_ != frame_w || h_ != frame_h) {
            gpu_ = nullptr;
            staging_ = nullptr;
            D3D11_TEXTURE2D_DESC td{};
            td.Width = frame_w;
            td.Height = frame_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            HRESULT hr = device->CreateTexture2D(&td, nullptr, staging_.put());
            if (FAILED(hr)) { error = Hr("CreateTexture2D(NV12 staging)", hr); return false; }
            td.Usage = D3D11_USAGE_DEFAULT;
            td.CPUAccessFlags = 0;
            // A video processor input view refused (E_INVALIDARG) an NV12 texture bound only as a
            // shader resource; as a render target it takes it.
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            hr = device->CreateTexture2D(&td, nullptr, gpu_.put());
            if (FAILED(hr)) { staging_ = nullptr; error = Hr("CreateTexture2D(NV12)", hr); return false; }
            w_ = frame_w;
            h_ = frame_h;
        }

        // The buffer's own pitch where it has one (a 2D buffer), else the type's stride.
        BYTE* src = nullptr;
        LONG pitch = 0;
        DWORD length = 0;
        com_ptr<IMF2DBuffer> two_d;
        buffer->QueryInterface(IID_PPV_ARGS(two_d.put()));
        HRESULT hr = two_d ? two_d->Lock2D(&src, &pitch) : E_NOINTERFACE;
        if (FAILED(hr)) {
            two_d = nullptr;
            DWORD max_length = 0;
            hr = buffer->Lock(&src, &max_length, &length);
            if (FAILED(hr)) { error = Hr("IMFMediaBuffer::Lock", hr); return false; }
            pitch = default_stride > 0 ? default_stride : static_cast<LONG>(frame_w);
            if (static_cast<uint64_t>(pitch) * frame_h * 3 / 2 > length) {
                buffer->Unlock();
                error = "the decoder's frame is smaller than its size says";
                return false;
            }
        }
        if (pitch < static_cast<LONG>(frame_w)) {  // bottom-up or malformed; NV12 never is
            if (two_d) two_d->Unlock2D(); else buffer->Unlock();
            error = "the decoder's frame layout is unsupported";
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE map{};
        hr = context->Map(staging_.get(), 0, D3D11_MAP_WRITE, 0, &map);
        if (SUCCEEDED(hr)) {
            auto* dst = static_cast<BYTE*>(map.pData);
            // Y, then the interleaved UV plane: each starts after the full height of its own surface.
            for (uint32_t y = 0; y < frame_h; ++y)
                std::memcpy(dst + size_t(y) * map.RowPitch, src + size_t(y) * pitch, frame_w);
            BYTE* dst_uv = dst + size_t(map.RowPitch) * frame_h;
            const BYTE* src_uv = src + size_t(pitch) * frame_h;
            for (uint32_t y = 0; y < frame_h / 2; ++y)
                std::memcpy(dst_uv + size_t(y) * map.RowPitch, src_uv + size_t(y) * pitch, frame_w);
            context->Unmap(staging_.get(), 0);
        }
        if (two_d) two_d->Unlock2D(); else buffer->Unlock();
        if (FAILED(hr)) { error = Hr("Map(NV12 staging)", hr); return false; }
        context->CopyResource(gpu_.get(), staging_.get());
        return true;
    }

    ID3D11Texture2D* Texture() const { return gpu_.get(); }

private:
    com_ptr<ID3D11Texture2D> staging_, gpu_;
    uint32_t                 w_ = 0, h_ = 0;
};

// The reader's current output size and stride for `stream`, re-read when it says the type changed.
bool ReadOutputType(IMFSourceReader* reader, DWORD stream, uint32_t& w, uint32_t& h, int32_t& stride) {
    com_ptr<IMFMediaType> type;
    if (FAILED(reader->GetCurrentMediaType(stream, type.put()))) return false;
    UINT32 fw = 0, fh = 0;
    if (FAILED(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &fw, &fh))) return false;
    w = fw;
    h = fh;
    stride = static_cast<int32_t>(MFGetAttributeUINT32(type.get(), MF_MT_DEFAULT_STRIDE, 0));
    return true;
}

struct MfSession {
    bool ok = false;
    MfSession() { ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)); }
    ~MfSession() { if (ok) MFShutdown(); }
};

}  // namespace

TrimResult ReencodeClip(const std::wstring& src, const std::wstring& dst, double start_s, double end_s,
                        const std::vector<bool>* keep_audio, const ReencodeOptions& options,
                        const ReencodeProgress& progress) {
    return ReencodeClip(src, dst, std::vector<ClipRange>{{start_s, end_s}}, keep_audio, options, progress);
}

namespace {

// One encode. With `max_bytes`, `scale` is how much of the planned rate to use, and `over` comes back as the
// size it reached (or was heading for) as a share of the most allowed, above 1 when it was given up.
TrimResult EncodeRanges(const std::wstring& src, const std::wstring& dst, std::vector<ClipRange> ranges,
                        const std::vector<bool>* keep_audio, const ReencodeOptions& options,
                        const ReencodeProgress& progress, double scale, double& over) {
    TrimResult r;
    over = 0.0;
    ClipInfo info;
    if (!ReadClipInfo(src, info, &r.error)) return r;
    const uint32_t fps = static_cast<uint32_t>(std::lround(info.fps));
    if (fps == 0 || info.duration_s <= 0.0) { r.error = "the clip has no frame rate"; return r; }
    const double clip_end = info.video_offset_s + info.duration_s;
    const double eps = 0.5 / fps;
    ranges = CleanRanges(std::move(ranges), clip_end, eps);
    if (ranges.empty()) { r.error = "nothing to keep"; return r; }
    AudioLevels levels{options.gains, options.max_bytes > 0};
    if (!CanJoinClipAudio(info, ranges.size(), keep_audio, levels, r.error)) return r;
    // A frame pass hands back 0 or 1 frames per frame, so its rate is at most the source's.
    FramePass* const pass    = options.pass;
    const uint32_t   out_fps = pass ? pass->OutFps() : fps;
    if (pass && ranges.size() > 1) { r.error = "a frame pass takes one part of a clip"; return r; }
    if (out_fps == 0 || out_fps > fps) { r.error = "the frame rate asked for is above the clip's"; return r; }

    // The GPU that encodes decodes too, so frames never cross adapters.
    std::optional<EncodeAdapter> adapter = ResolveEncodeAdapter(options.adapter);
    if (!adapter) { r.error = "no GPU to decode on"; return r; }
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> context;
    if (!CreateD3D11DeviceOnAdapter(adapter->luid, device, context, r.error, D3D11_CREATE_DEVICE_VIDEO_SUPPORT)) return r;
    // Media Foundation's decoder and this thread share the immediate context (engine.md).
    com_ptr<ID3D11Multithread> mt = device.as<ID3D11Multithread>();
    mt->SetMultithreadProtected(TRUE);

    // The encoder first: no point decoding for one that won't open.
    const bool hardware = adapter->backend != EncoderBackend::X264;
    const VideoCodec wanted = hardware ? options.codec.value_or(info.codec) : VideoCodec::H264;
    // The image, not the coded size: a padded source's extra rows would become picture.
    const ClipCrop crop = FitCrop(options.crop, info.picture_width, info.picture_height);
    const RECT source = crop.On() ? RECT{static_cast<LONG>(crop.x), static_cast<LONG>(crop.y), static_cast<LONG>(crop.x + crop.w), static_cast<LONG>(crop.y + crop.h)}
                                  : RECT{0, 0, static_cast<LONG>(info.picture_width), static_cast<LONG>(info.picture_height)};
    VideoSize picture{static_cast<uint32_t>(source.right - source.left), static_cast<uint32_t>(source.bottom - source.top)};
    uint32_t source_kbps = KeptKbps(info, picture.width, picture.height);
    if (options.max_bytes) {
        bool audible = false;
        for (size_t t = 0; t < info.audio_track_names.size(); ++t) audible |= AudioKept(keep_audio, t);
        const SmallFilePlan fit = PlanSmallClip(info, picture.width, picture.height, RangesLength(ranges), options.max_bytes, wanted, audible, scale);
        if (!fit.fits) { r.error = "too long for that file size"; return r; }
        picture         = {fit.width, fit.height};
        levels.mix_kbps = fit.audio_kbps;
        // Said in the source's codec, as the rate below is.
        source_kbps = (std::max)(1u, static_cast<uint32_t>(BitrateForOpenedCodec(fit.video_kbps, wanted, info.codec)));
    }
    const EncodePlan plan = PlanEncode(picture, wanted, adapter->av1_align_w, adapter->av1_align_h,
                                       options.av1_unaligned);
    EncoderOptions opts = options.encoder;
    opts.codec = plan.codec;
    // The source's bitrate, so the trim is about the size a copy would be. A size to stay under needs the
    // rate held all along: vbr went 6% over, so it had to start again.
    opts.rate_control = options.max_bytes ? "cbr" : "vbr";
    const uint32_t out_w = plan.size.width, out_h = plan.size.height;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = out_w;
    td.Height = out_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    com_ptr<ID3D11Texture2D> slot;
    HRESULT hr = device->CreateTexture2D(&td, nullptr, slot.put());
    if (FAILED(hr)) { r.error = Hr("CreateTexture2D(slot)", hr); return r; }

    EncoderBackend used = adapter->backend;
    std::unique_ptr<IVideoEncoder> encoder = CreateVideoEncoder(used);
    uint32_t kbps = BitrateForOpenedCodec(source_kbps, info.codec, plan.codec);
    bool opened = encoder->TryOpen(device.get(), out_w, out_h, out_fps, kbps, options.keyframe_sec, opts) &&
                  encoder->RegisterSlot(slot.get(), out_w, out_h);
    if (!opened && hardware) {
        Log::Warn("reencode: %s would not open (%s); encoding on the CPU", BackendName(adapter->backend),
                  encoder->FaultReason().c_str());
        used = EncoderBackend::X264;
        encoder = CreateVideoEncoder(used);
        opts.codec = VideoCodec::H264;
        kbps = BitrateForOpenedCodec(source_kbps, info.codec, VideoCodec::H264);
        opened = encoder->TryOpen(device.get(), out_w, out_h, out_fps, kbps, options.keyframe_sec, opts) &&
                 encoder->RegisterSlot(slot.get(), out_w, out_h);
    }
    if (!opened) { r.error = "the encoder would not open: " + encoder->FaultReason(); return r; }

    Nv12ToBgra convert;
    if (!convert.Open(device.get(), context.get(), slot.get(), out_w, out_h, r.error)) return r;
    const uint32_t total = static_cast<uint32_t>((std::max)(1LL, std::llround(RangesLength(ranges) * fps)));
    if (pass && !pass->Open(device.get(), out_w, out_h, fps, total, r.error)) return r;

    MfSession mf;
    if (!mf.ok) { r.error = "Media Foundation would not start"; return r; }
    UINT token = 0;
    com_ptr<IMFDXGIDeviceManager> manager;
    hr = MFCreateDXGIDeviceManager(&token, manager.put());
    if (SUCCEEDED(hr)) hr = manager->ResetDevice(device.get(), token);
    if (FAILED(hr)) { r.error = Hr("MFCreateDXGIDeviceManager", hr); return r; }
    com_ptr<IMFAttributes> attr;
    MFCreateAttributes(attr.put(), 2);
    if (options.gpu_decode) {
        attr->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager.get());
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    }
    com_ptr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromURL(src.c_str(), attr.get(), reader.put());
    if (FAILED(hr)) { r.error = Hr("MFCreateSourceReaderFromURL", hr); return r; }
    const DWORD kVideo = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(kVideo, TRUE);
    com_ptr<IMFMediaType> type;
    MFCreateMediaType(type.put());
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = reader->SetCurrentMediaType(kVideo, nullptr, type.get());
    if (FAILED(hr)) {
        r.error = info.codec == VideoCodec::AV1    ? "no AV1 decoder (the AV1 Video Extension)"
                  : info.codec == VideoCodec::HEVC ? "no HEVC decoder (the HEVC Video Extensions)"
                                                   : Hr("SetCurrentMediaType(NV12)", hr);
        return r;
    }
    uint32_t frame_w = 0, frame_h = 0;
    int32_t frame_stride = 0;
    ReadOutputType(reader.get(), kVideo, frame_w, frame_h, frame_stride);
    Nv12Upload upload;

    Spill spill(dst + L".part.video");
    if (!spill.Ok()) {
        const DWORD err = GetLastError();
        Log::Warn("reencode: could not create %ls.part.video (error %lu)", dst.c_str(), err);
        r.error = "could not create the scratch file (error " + std::to_string(err) + ")";
        return r;
    }
    std::vector<MuxVideoSample> samples;
    // The part being written, the time of its first frame (below 0: none yet) and its first tick.
    double   start_s = 0.0, end_s = 0.0;
    double   first_s = -1.0, last_s = 0.0;
    uint64_t base_tick = 0;
    bool     last_range = true;
    double pass_first_s = 0.0;  // with a pass: the time of the frame its first output answered
    double out_end = 0.0;       // where the last frame stops showing
    uint64_t last_tick = 0;
    uint32_t pass_frames = 0;   // frames the pass was given
    // What the video may take: the rest is the audio and the file's tables.
    const double video_most = options.max_bytes ? static_cast<double>(options.max_bytes) - RangesLength(ranges) * (levels.mix_kbps * 1.03 + 4.0) * 125.0 : 0.0;
    // Encodes what the slot holds as the sample at `tick`.
    const auto encode = [&](uint64_t tick) {
        const IVideoEncoder::AccessUnit au = encoder->EncodeSlot(0, out_w, out_h, tick);
        if (!au.ok) { r.error = "encoding failed: " + encoder->FaultReason(); return false; }
        if (samples.empty() && !au.is_keyframe) {
            encoder->UnlockLast();
            r.error = "the encoder's first frame isn't a keyframe";
            return false;
        }
        const bool appended = spill.Append(au.data, au.size);
        encoder->UnlockLast();
        if (!appended) { r.error = "could not write the scratch file (disk full?)"; return false; }
        if (video_most > 0.0 && static_cast<double>(spill.Size()) > video_most) {
            // Each part's ticks are rounded on their own, so the last can lie past `total`.
            const double through = (std::clamp)(static_cast<double>(tick + 1) / total, 0.1, 1.0);
            over = static_cast<double>(spill.Size()) / video_most / through;
            r.error = "over the file size";
            return false;
        }
        samples.push_back({au.is_keyframe, tick});
        last_tick = tick;
        return true;
    };
    // A decoded frame, with the layout it was decoded in (the next one's may differ).
    struct Decoded {
        com_ptr<IMFSample> sample;
        double             t = 0.0;
        uint32_t           w = 0, h = 0;
        int32_t            stride = 0;
    };
    // Encodes a frame on screen from `t` until `until`; `last`: nothing after it is wanted. False
    // with r.error set.
    const auto take = [&](const Decoded& frame, double t, double until, bool last) {
        com_ptr<IMFMediaBuffer> buffer;
        frame.sample->GetBufferByIndex(0, buffer.put());
        com_ptr<IMFDXGIBuffer> dxgi = buffer ? buffer.try_as<IMFDXGIBuffer>() : nullptr;
        com_ptr<ID3D11Texture2D> tex;
        UINT sub = 0;
        const bool on_gpu =
            dxgi && SUCCEEDED(dxgi->GetResource(IID_PPV_ARGS(tex.put()))) && SUCCEEDED(dxgi->GetSubresourceIndex(&sub));
        if (!on_gpu && !buffer) { r.error = "the decoder returned an empty frame"; return false; }
        if (first_s < 0.0) {
            first_s = t;
            if (!on_gpu && samples.empty()) Log::Info("reencode: the decoder returns system memory; uploading %ux%u frames", frame.w, frame.h);
        }
        // Not all of a held last frame: up to the first tick at or after the end.
        if (last) out_end = until = (std::min)(until, first_s + std::ceil((end_s - eps - first_s) * fps) / fps);
        uint64_t tick = base_tick + static_cast<uint64_t>((std::max)(0LL, std::llround((t - first_s) * fps)));
        if (!pass && !samples.empty() && tick <= last_tick) tick = last_tick + 1;
        const uint64_t next_tick =
            (std::max)(tick + 1, base_tick + static_cast<uint64_t>((std::max)(0LL, std::llround((until - first_s) * fps))));
        const auto fill_slot = [&] {
            mt->Enter();
            bool converted = true;
            if (!on_gpu) {
                converted = upload.Upload(device.get(), context.get(), buffer.get(), frame.w, frame.h, frame.stride, r.error);
                tex.copy_from(upload.Texture());
                sub = 0;
            }
            if (converted) converted = convert.Convert(tex.get(), sub, source, r.error);
            mt->Leave();
            return converted;
        };
        const auto report = [&](uint64_t ticks_done) {
            uint32_t done = static_cast<uint32_t>(ticks_done);
            if (last && last_range && ticks_done == next_tick) done = (std::max)(done, total);
            if (!progress || progress(done, (std::max)(total, done))) return true;
            r.error = "cancelled";
            return false;
        };
        if (!pass) return fill_slot() && encode(tick) && report(next_tick);
        // A pass's frames are its own: one tick each at its rate, in the order it hands them back,
        // from the time of the frame its first one answered (one that holds frames back starts
        // later, and the audio and markers with it). So it gets a held frame once per tick, or the
        // output would skip the hold and run ahead of its sound.
        for (; tick < next_tick; ++tick) {
            if (!fill_slot()) return false;
            last_s = first_s + static_cast<double>(tick) / fps;
            bool out = true;
            if (!pass->Frame(slot.get(), pass_frames, last_s, out, r.error)) return false;
            ++pass_frames;
            if (out && samples.empty()) pass_first_s = last_s;
            if (out && !encode(samples.size())) return false;
            if (!report(tick + 1)) return false;
        }
        return true;
    };
    std::vector<JoinSpan> written;  // the parts as they came out, on frame boundaries
    for (size_t part_index = 0; part_index < ranges.size(); ++part_index) {
        start_s    = ranges[part_index].start_s;
        end_s      = ranges[part_index].end_s;
        last_range = part_index + 1 == ranges.size();
        first_s    = -1.0;
        // From the keyframe at or before the start; the frames ahead of it are decoded and dropped.
        double seek_s = info.video_offset_s;
        for (double k : info.keyframes_s) if (k <= start_s + eps) seek_s = k;
        if (part_index > 0 || seek_s > info.video_offset_s + eps) {
            PROPVARIANT pos;
            PropVariantInit(&pos);
            pos.vt = VT_I8;
            pos.hVal.QuadPart = std::llround((seek_s - info.video_offset_s) * 1e7);
            hr = reader->SetCurrentPosition(GUID_NULL, pos);
            if (FAILED(hr)) { r.error = Hr("SetCurrentPosition", hr); return r; }
        }
        // The newest frame decoded: how long it shows is known only from the next one.
        Decoded shown;
        for (;;) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            com_ptr<IMFSample> sample;
            hr = reader->ReadSample(kVideo, 0, nullptr, &flags, &ts, sample.put());
            if (FAILED(hr)) { r.error = Hr("ReadSample", hr); return r; }
            const bool ended = (flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0;
            if (!ended && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))
                ReadOutputType(reader.get(), kVideo, frame_w, frame_h, frame_stride);
            if (!ended && !sample) continue;
            const double t    = ended ? clip_end : static_cast<double>(ts) / 1e7 + info.video_offset_s;
            const bool   last = ended || t >= end_s - eps;
            if (shown.sample && shown.t >= start_s - eps) {
                if (!take(shown, shown.t, t, last)) return r;
            } else if (shown.sample && t > start_s + eps) {
                // Held from before the start (over a GPU hang): it opens the output, from the start.
                if (!take(shown, shown.t + std::round((start_s - shown.t) * fps) / fps, t, last)) return r;
            }
            if (last) break;
            shown = {std::move(sample), t, frame_w, frame_h, frame_stride};
        }
        if (first_s < 0.0) continue;  // not one frame of it
        written.push_back({first_s, out_end, static_cast<double>(base_tick) / fps});
        if (!pass) base_tick = (std::max)(last_tick + 1, base_tick + static_cast<uint64_t>((std::max)(0LL, std::llround((out_end - first_s) * fps))));
    }
    for (bool out = pass != nullptr; out;) {
        if (!pass->Flush(slot.get(), out, r.error)) return r;
        if (out && samples.empty()) pass_first_s = last_s;
        if (out && !encode(samples.size())) return r;
    }
    if (samples.empty()) { r.error = pass_frames ? "the frame pass handed no frames back" : "no frames decoded in the range"; return r; }
    if (pass) first_s = pass_first_s;
    // A pass's frames last 1 / its rate each: the audio follows them.
    if (pass) out_end = (std::min)(out_end, first_s + static_cast<double>(samples.size()) / out_fps);
    if (pass) written = {{first_s, out_end, 0.0}};
    r.start_s = written.front().start_s;
    r.end_s   = written.back().end_s;
    const uint64_t end_tick =
        pass ? static_cast<uint64_t>((std::max)(0LL, std::llround((out_end - first_s) * out_fps))) : base_tick;
    const uint32_t last_ticks = static_cast<uint32_t>((std::max)(uint64_t{1}, end_tick > last_tick ? end_tick - last_tick : 1));

    std::vector<MuxAudioTrack> audio;
    if (!JoinClipAudio(src, written, keep_audio, levels, audio, r.error)) return r;

    const std::vector<uint8_t>& header = encoder->SequenceParams();
    uint32_t coded_w = out_w, coded_h = out_h;
    if (encoder->Codec() == VideoCodec::AV1) Av1CodedSize(header.data(), header.size(), coded_w, coded_h);
    auto read = [&](size_t i, std::vector<uint8_t>& annexb) { return spill.Read(i, annexb); };
    const std::wstring part = dst + L".part";
    // A marker's `ms` counts from the source's first frame, not its presentation time.
    std::vector<MarkerCut> cuts;
    for (const JoinSpan& w : written) cuts.push_back({w.start_s - info.video_offset_s, w.end_s - info.video_offset_s, w.out_s});
    const MuxMarkers markers = CutFileMarkers(info.markers_json, cuts, out_fps);
    const MuxFile target = options.output ? MuxFile::Open(options.output) : MuxFile(part);
    if (!MuxWriteMp4(target, header, coded_w, coded_h, out_fps, samples, read, audio, encoder->Codec(), last_ticks,
                     MuxPicture{out_w, out_h}, markers)) {
        if (!options.output) DeleteFileW(part.c_str());
        r.error = "writing the trimmed clip failed (see the log)";
        return r;
    }
    if (options.max_bytes && !options.output) {
        WIN32_FILE_ATTRIBUTE_DATA file{};
        if (GetFileAttributesExW(part.c_str(), GetFileExInfoStandard, &file))
            over = static_cast<double>((uint64_t{file.nFileSizeHigh} << 32) | file.nFileSizeLow) / static_cast<double>(options.max_bytes);
        if (over > 1.0) {
            DeleteFileW(part.c_str());
            r.error = "over the file size";
            return r;
        }
    }
    if (!options.output &&
        !MoveFileExW(part.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(part.c_str());
        r.error = "could not rename the trimmed clip into place";
        return r;
    }
    Log::Info("reencode: %zu frames %.3f-%.3f s in %zu part(s), %s %s %ux%u at %u kbps", samples.size(), r.start_s, r.end_s, written.size(),
              BackendName(used),
              VideoCodecName(encoder->Codec()), coded_w, coded_h, kbps);
    r.ok = true;
    return r;
}

}  // namespace

TrimResult ReencodeClip(const std::wstring& src, const std::wstring& dst, std::vector<ClipRange> ranges,
                        const std::vector<bool>* keep_audio, const ReencodeOptions& options,
                        const ReencodeProgress& progress) {
    if (options.copy_video && ranges.size() == 1 && !options.crop.On() && !options.codec) {
        const AudioLevels levels{options.gains, options.max_bytes > 0};
        const auto audio = [&](double start_s, double end_s, std::vector<MuxAudioTrack>& out, std::string& error) {
            return JoinClipAudio(src, {{start_s, end_s, 0.0}}, keep_audio, levels, out, error);
        };
        TrimResult r = TrimClip(src, dst, ranges[0].start_s, ranges[0].end_s, keep_audio, audio);
        if (!r.ok || !options.max_bytes) {
            if (r.ok && progress) progress(1, 1);
            return r;
        }
        WIN32_FILE_ATTRIBUTE_DATA file{};
        if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &file) && !file.nFileSizeHigh && file.nFileSizeLow <= options.max_bytes) {
            if (progress) progress(1, 1);
            return r;  // small enough as it is
        }
        DeleteFileW(dst.c_str());
    }
    double over = 0.0, scale = 1.0;
    if (!options.max_bytes) return EncodeRanges(src, dst, std::move(ranges), keep_audio, options, progress, scale, over);
    // An encoder may land above the rate it was asked for: again, lower by as much. The last frame's
    // report waits until the size is known, for it says the file is as good as done.
    uint32_t all = 1;
    const auto held = [&](uint32_t done, uint32_t total) {
        all = (std::max)(total, 1u);
        return !progress || progress(all > 1 ? (std::min)(done, all - 1) : 0, all);
    };
    TrimResult r;
    for (int tries = 0; tries < 4; ++tries) {
        r = EncodeRanges(src, dst, ranges, keep_audio, options, held, scale, over);
        if (r.ok || over <= 1.0) break;
        Log::Info("reencode: %.0f%% of the size allowed at %.0f%% of the rate; again, lower", over * 100.0, scale * 100.0);
        scale *= (std::clamp)(0.96 / over, 0.3, 0.92);
    }
    if (r.ok && progress) progress(all, all);
    return r;
}

}  // namespace ombra
