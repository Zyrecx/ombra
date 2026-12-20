#include "ombra/qsv_encoder.h"

#include "ombra/av1.h"
#include "ombra/crash_upload.h"
#include "ombra/die.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <algorithm>

namespace ombra {

namespace {

// How long one SyncOperation may block for the frame just submitted, how long EncodeSlot keeps
// waiting for it before it faults, and how long Close waits on top of that before it leaks the
// encoder. As AmfEncoder's.
constexpr mfxU32  kSyncWaitMs        = 500;
constexpr int64_t kLateFrameBudgetMs = 2000;
constexpr mfxU32  kCloseWaitMs       = 2000;

constexpr size_t kMaxHeaderBytes = 1024;

int64_t MsSince(int64_t qpc) { return (QpcNow() - qpc) * 1000 / QpcFrequency(); }

uint16_t U16(uint32_t v) { return static_cast<uint16_t>((std::min)(v, 65535u)); }

mfxVariant Variant(mfxU32 v) {
    mfxVariant x{};
    x.Type     = MFX_VARIANT_TYPE_U32;
    x.Data.U32 = v;
    return x;
}

bool AdapterDescOf(ID3D11Device* device, DXGI_ADAPTER_DESC& desc) {
    winrt::com_ptr<IDXGIDevice>  dxgi;
    winrt::com_ptr<IDXGIAdapter> adapter;
    return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgi.put()))) && SUCCEEDED(dxgi->GetAdapter(adapter.put())) &&
           SUCCEEDED(adapter->GetDesc(&desc));
}

// The index DXGI gives this GPU right now, which is how the dispatcher names one.
bool DxgiIndexOf(ID3D11Device* device, UINT& index, UINT& device_id) {
    DXGI_ADAPTER_DESC own{};
    if (!AdapterDescOf(device, own)) return false;
    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) return false;
    for (UINT i = 0;; ++i) {
        winrt::com_ptr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, a.put()) != S_OK) return false;
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(a->GetDesc1(&d)) && SameLuid(d.AdapterLuid, own.AdapterLuid)) {
            index     = i;
            device_id = own.DeviceId;
            return true;
        }
    }
}

}  // namespace

mfxU32 QsvCodecId(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::AV1: return MFX_CODEC_AV1;
        case VideoCodec::HEVC: return MFX_CODEC_HEVC;
        default: return MFX_CODEC_AVC;
    }
}

QsvBitrate QsvBitrateFor(uint32_t target_kbps, uint32_t peak_kbps) {
    peak_kbps              = (std::max)(peak_kbps, target_kbps);
    const uint32_t buffer  = (std::max)(peak_kbps / 8, 1u);
    const uint32_t divisor = peak_kbps / 65536 + 1;
    QsvBitrate     b;
    b.multiplier = U16(divisor);
    b.target     = U16(target_kbps / divisor);
    b.peak       = U16(peak_kbps / divisor);
    b.buffer_kb  = U16((buffer + divisor - 1) / divisor);
    return b;
}

uint16_t QsvTargetUsageFor(const std::string& preset, uint32_t balanced_us, uint32_t width, uint32_t height,
                           uint32_t fps) {
    uint16_t usage = MFX_TARGETUSAGE_BALANCED;
    if (preset.size() == 2 && preset[0] == 'p' && preset[1] >= '1' && preset[1] <= '7')
        usage = static_cast<uint16_t>('8' - preset[1]);
    // 1080p HEVC on a 10th gen iGPU: 18 ms a frame at 4, 5.6 ms at 7.
    constexpr uint64_t kSlowGpuUs = 18000;
    uint64_t us = uint64_t(balanced_us ? balanced_us : kSlowGpuUs) * width * height / (1920 * 1080);
    if (usage < MFX_TARGETUSAGE_BALANCED) us *= 2;  // setting 1 there: 1.9x the time of 4 for H.264, 1.3x for HEVC
    // Half the frame's time: the same GPU may be drawing the game and the desktop.
    return us * 2 * fps <= 1000000 ? usage : uint16_t{MFX_TARGETUSAGE_BEST_SPEED};
}

QsvParams::QsvParams(const QsvRequest& r) {
    const bool av1  = r.codec == VideoCodec::AV1;
    const bool hevc = r.codec == VideoCodec::HEVC;

    // One frame in, one frame out: no frames queued (AsyncDepth 1), no B-frames (GopRefDist 1), no
    // lookahead (the rate controls below have none).
    video.AsyncDepth      = 1;
    video.IOPattern       = MFX_IOPATTERN_IN_VIDEO_MEMORY;
    mfxInfoMFX& m         = video.mfx;
    m.CodecId             = QsvCodecId(r.codec);
    m.CodecProfile        = U16(av1 ? MFX_PROFILE_AV1_MAIN : hevc ? MFX_PROFILE_HEVC_MAIN : MFX_PROFILE_AVC_HIGH);
    // AV1 exists only on the fixed-function encoder. For the others the runtime picks the one the GPU has.
    m.LowPower            = U16(av1 ? MFX_CODINGOPTION_ON : MFX_CODINGOPTION_UNKNOWN);
    m.TargetUsage         = r.target_usage;
    m.GopRefDist          = 1;
    m.GopPicSize          = U16(r.fps * r.keyframe_sec);
    m.GopOptFlag          = MFX_GOP_CLOSED | MFX_GOP_STRICT;
    // Every GOP starts with an IDR. HEVC counts differently: 0 would make only the first one an IDR.
    m.IdrInterval         = hevc ? 1 : 0;
    m.NumSlice            = r.codec == VideoCodec::H264 ? 1 : 0;

    mfxFrameInfo& f = m.FrameInfo;
    f.FourCC        = MFX_FOURCC_NV12;
    f.ChromaFormat  = MFX_CHROMAFORMAT_YUV420;
    f.PicStruct     = MFX_PICSTRUCT_PROGRESSIVE;
    f.Width         = U16((r.width + 15) & ~15u);
    f.Height        = U16((r.height + 15) & ~15u);
    f.CropW         = U16(r.width);
    f.CropH         = U16(r.height);
    f.FrameRateExtN = r.fps;
    f.FrameRateExtD = 1;

    if (r.options.rate_control == "cqp") {
        // AV1's quantizer index runs 0-255 against 0-51. 0 means "not set" to the API.
        const uint32_t qp = av1 ? (std::min)(r.options.cq, 63u) * 4 : (std::min)(r.options.cq, 51u);
        m.RateControlMethod = MFX_RATECONTROL_CQP;
        m.QPI = m.QPP = m.QPB = U16((std::max)(qp, 1u));
    } else {
        const bool     cbr  = r.options.rate_control == "cbr";
        const uint32_t peak = cbr                              ? r.bitrate_kbps
                              : r.options.max_bitrate_kbps > 0 ? r.options.max_bitrate_kbps
                                                               : r.bitrate_kbps + r.bitrate_kbps / 4;
        const QsvBitrate b   = QsvBitrateFor(r.bitrate_kbps, peak);
        m.RateControlMethod  = U16(cbr ? MFX_RATECONTROL_CBR : MFX_RATECONTROL_VBR);
        m.BRCParamMultiplier = b.multiplier;
        m.TargetKbps         = b.target;
        m.MaxKbps            = b.peak;
        m.BufferSizeInKB     = b.buffer_kb;
    }

    // BT.709 limited range, written explicitly (Nv12Converter's output).
    signal.Header                   = {MFX_EXTBUFF_VIDEO_SIGNAL_INFO, sizeof(signal)};
    signal.VideoFormat              = 5;  // unspecified
    signal.ColourDescriptionPresent = 1;
    signal.ColourPrimaries = signal.TransferCharacteristics = signal.MatrixCoefficients = 1;
    ext.push_back(&signal.Header);
    if (av1) {
        // Two tile columns from 4K up, as OBS.
        if (uint64_t(r.width) * r.height >= 3840ull * 2160) {
            tiles.Header         = {MFX_EXTBUFF_AV1_TILE_PARAM, sizeof(tiles)};
            tiles.NumTileRows    = 1;
            tiles.NumTileColumns = 2;
            ext.push_back(&tiles.Header);
        }
        // Bare OBUs, no IVF container around each frame. The buffer is newer than AV1 itself.
        if (r.api_major > 2 || (r.api_major == 2 && r.api_minor >= 5)) {
            av1_stream.Header          = {MFX_EXTBUFF_AV1_BITSTREAM_PARAM, sizeof(av1_stream)};
            av1_stream.WriteIVFHeaders = MFX_CODINGOPTION_OFF;
            ext.push_back(&av1_stream.Header);
        }
    }
    video.ExtParam    = ext.data();
    video.NumExtParam = static_cast<mfxU16>(ext.size());
}

struct QsvEncoder::Session {
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::com_ptr<ID3D11Multithread>   multithread;
    QsvSession                          runtime;
    mfxSession                          session = nullptr;  // runtime's
    mfxFrameAllocator                   allocator{};
    uint32_t                            refused_fourcc = 0;  // a frame format Alloc doesn't make
    mfxFrameAllocResponse               pool{};
    std::vector<Nv12Target>             targets;   // one per pool texture
    std::vector<mfxFrameSurface1>       surfaces;  // likewise
    std::unique_ptr<uint8_t[]>          bits;      // left uninitialised: only the pages frames reach become resident
    mfxBitstream                        bitstream{};
    mfxSyncPoint                        pending = nullptr;  // submitted, and no sync has returned it

    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() {
        // The runtime calls Free on the allocator until MFXClose returns.
        if (session) MFXVideoENCODE_Close(session);
        targets.clear();
        Free(this, &pool);
        runtime.Close();
    }

    static mfxStatus MFX_CDECL Alloc(mfxHDL self, mfxFrameAllocRequest* request, mfxFrameAllocResponse* response);
    static mfxStatus MFX_CDECL Lock(mfxHDL self, mfxMemId id, mfxFrameData* data);
    static mfxStatus MFX_CDECL Unlock(mfxHDL self, mfxMemId id, mfxFrameData* data);
    static mfxStatus MFX_CDECL Handle(mfxHDL self, mfxMemId id, mfxHDL* handle);
    static mfxStatus MFX_CDECL Free(mfxHDL self, mfxFrameAllocResponse* response);
};

// The runtime asks for the encoder's working memory here (NV12 reference frames, and the buffers the
// GPU writes the bitstream to, which it calls P8 frames); Open asks for the input pool.
mfxStatus MFX_CDECL QsvEncoder::Session::Alloc(mfxHDL self, mfxFrameAllocRequest* request,
                                               mfxFrameAllocResponse* response) {
    auto* s   = static_cast<Session*>(self);
    *response = {};
    if (request->Type & MFX_MEMTYPE_SYSTEM_MEMORY) return MFX_ERR_UNSUPPORTED;
    const mfxFrameInfo& info = request->Info;
    if (info.FourCC != MFX_FOURCC_P8 && info.FourCC != MFX_FOURCC_NV12) {
        s->refused_fourcc = info.FourCC;
        return MFX_ERR_UNSUPPORTED;
    }
    const mfxU16 count       = request->NumFrameSuggested;
    auto**       frames      = new ID3D11Resource*[count]{};
    response->mids           = reinterpret_cast<mfxMemId*>(frames);
    response->NumFrameActual = count;
    for (mfxU16 i = 0; i < count; ++i) {
        HRESULT hr;
        if (info.FourCC == MFX_FOURCC_P8) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth      = UINT{info.Width} * info.Height;
            bd.Usage          = D3D11_USAGE_STAGING;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Buffer* buffer = nullptr;
            hr        = s->device->CreateBuffer(&bd, nullptr, &buffer);
            frames[i] = buffer;
        } else {
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = info.Width;
            td.Height           = info.Height;
            td.MipLevels        = 1;
            td.ArraySize        = 1;
            td.Format           = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            // Input frames are drawn into; see CreateNv12Target on why they aren't DECODER too.
            td.BindFlags = request->Type & MFX_MEMTYPE_EXTERNAL_FRAME ? D3D11_BIND_RENDER_TARGET : D3D11_BIND_DECODER;
            ID3D11Texture2D* texture = nullptr;
            hr        = s->device->CreateTexture2D(&td, nullptr, &texture);
            frames[i] = texture;
        }
        if (FAILED(hr)) {
            Free(self, response);
            return MFX_ERR_MEMORY_ALLOC;
        }
    }
    return MFX_ERR_NONE;
}

mfxStatus MFX_CDECL QsvEncoder::Session::Lock(mfxHDL self, mfxMemId id, mfxFrameData* data) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(static_cast<Session*>(self)->context->Map(static_cast<ID3D11Resource*>(id), 0, D3D11_MAP_READ, 0, &mapped)))
        return MFX_ERR_LOCK_MEMORY;
    data->Y         = static_cast<mfxU8*>(mapped.pData);
    data->PitchHigh = static_cast<mfxU16>(mapped.RowPitch >> 16);
    data->PitchLow  = static_cast<mfxU16>(mapped.RowPitch & 0xffff);
    return MFX_ERR_NONE;
}

mfxStatus MFX_CDECL QsvEncoder::Session::Unlock(mfxHDL self, mfxMemId id, mfxFrameData* data) {
    static_cast<Session*>(self)->context->Unmap(static_cast<ID3D11Resource*>(id), 0);
    if (data) data->Y = nullptr;
    return MFX_ERR_NONE;
}

mfxStatus MFX_CDECL QsvEncoder::Session::Handle(mfxHDL, mfxMemId id, mfxHDL* handle) {
    auto* pair   = reinterpret_cast<mfxHDLPair*>(handle);  // D3D11 handles are a resource and its array index
    pair->first  = id;
    pair->second = nullptr;
    return MFX_ERR_NONE;
}

mfxStatus MFX_CDECL QsvEncoder::Session::Free(mfxHDL, mfxFrameAllocResponse* response) {
    auto** frames = reinterpret_cast<ID3D11Resource**>(response->mids);
    if (!frames) return MFX_ERR_NONE;
    for (mfxU16 i = 0; i < response->NumFrameActual; ++i)
        if (frames[i]) frames[i]->Release();
    delete[] frames;
    *response = {};
    return MFX_ERR_NONE;
}

QsvEncoder::QsvEncoder() = default;
QsvEncoder::~QsvEncoder() { Close(); }

bool QsvEncoder::OpenFailed(const std::string& what, mfxStatus sts) {
    std::string reason = what;
    if (sts != MFX_ERR_NONE) reason += "  (mfxStatus " + std::to_string(sts) + ")";
    if (!nonfatal_open_) die(reason.c_str());
    fault_reason_ = reason;
    fault_code_   = what + ":" + std::to_string(sts);
    faulted_.store(true, std::memory_order_release);
    Log::Warn("encoder open failed  %s", reason.c_str());
    return false;
}

// Runtime faults on the pacer's tick path: logged once, since a faulted encoder is rebuilt, never reused.
IVideoEncoder::AccessUnit QsvEncoder::Fault(const char* what, mfxStatus sts) {
    fault_reason_ = std::string(what) + "  (mfxStatus " + std::to_string(sts) + ")";
    fault_code_   = std::string(what) + ":" + std::to_string(sts);
    faulted_.store(true, std::memory_order_release);
    Log::Warn("encoder fault  %s", fault_reason_.c_str());
    return AccessUnit{.ok = false};
}

void QsvSession::Close() {
    if (session) MFXClose(session);
    if (loader) MFXUnload(loader);
    session = nullptr;
    loader  = nullptr;
}

bool QsvSession::Open(ID3D11Device* device, std::string& what, mfxStatus& sts) {
    const auto failed = [&](std::string step, mfxStatus status = MFX_ERR_NONE) {
        what = std::move(step);
        sts  = status;
        return false;
    };
    UINT index = 0, device_id = 0;
    if (!DxgiIndexOf(device, index, device_id)) return failed("DXGI adapter index not found");

    loader              = MFXLoad();
    const mfxConfig cfg = loader ? MFXCreateConfig(loader) : nullptr;
    if (!cfg) return failed("MFXLoad");
    // With exactly these filters the dispatcher loads the runtime from the driver's own folder. Any
    // other one, the adapter's LUID included, also makes it search Ombra's folder and PATH, and takes
    // five times as long.
    static char name[] = "mfx-gen";
    mfxVariant  impl_name{};
    impl_name.Type     = MFX_VARIANT_TYPE_PTR;
    impl_name.Data.Ptr = name;
    const struct {
        const char* property;
        mfxVariant  value;
    } filters[] = {
        {"mfxImplDescription.Impl", Variant(MFX_IMPL_TYPE_HARDWARE)},
        {"mfxImplDescription.ImplName", impl_name},
        {"mfxImplDescription.VendorID", Variant(kVendorIntel)},
        {"mfxImplDescription.AccelerationMode", Variant(MFX_ACCEL_MODE_VIA_D3D11)},
        {"DXGIAdapterIndex", Variant(index)},
    };
    for (const auto& f : filters) {
        sts = MFXSetConfigFilterProperty(cfg, reinterpret_cast<const mfxU8*>(f.property), f.value);
        if (sts != MFX_ERR_NONE) return failed(std::string("MFXSetConfigFilterProperty(") + f.property + ")", sts);
    }
    sts = MFXCreateSession(loader, 0, &session);
    if (sts != MFX_ERR_NONE) {
        session = nullptr;
        return failed("MFXCreateSession", sts);
    }
    sts = MFXQueryVersion(session, &version);
    if (sts != MFX_ERR_NONE) return failed("MFXQueryVersion", sts);

    sts = MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, device);
    if (sts != MFX_ERR_NONE) return failed("SetHandle(D3D11)", sts);
    // The dispatcher also succeeds with a session on another GPU when the index no longer fits.
    mfxPlatform platform{};
    sts = MFXVideoCORE_QueryPlatform(session, &platform);
    if (sts == MFX_ERR_NONE && platform.DeviceId != 0 && platform.DeviceId != device_id)
        return failed("session is on another GPU");
    return true;
}

bool QsvEncoder::OpenSession(ID3D11Device* device) {
    s_ = std::make_unique<Session>();
    s_->device.copy_from(device);
    device->GetImmediateContext(s_->context.put());
    s_->multithread = s_->context.try_as<ID3D11Multithread>();
    // The runtime submits from its own threads. Capture::Open has already set this on its device.
    if (!s_->multithread) return OpenFailed("ID3D11Multithread missing");
    s_->multithread->SetMultithreadProtected(TRUE);

    std::string what;
    mfxStatus   sts = MFX_ERR_NONE;
    if (!s_->runtime.Open(device, what, sts)) return OpenFailed(what, sts);
    s_->session = s_->runtime.session;
    api_major_  = s_->runtime.version.Major;
    api_minor_  = s_->runtime.version.Minor;

    s_->allocator.pthis  = s_.get();
    s_->allocator.Alloc  = Session::Alloc;
    s_->allocator.Lock   = Session::Lock;
    s_->allocator.Unlock = Session::Unlock;
    s_->allocator.GetHDL = Session::Handle;
    s_->allocator.Free   = Session::Free;
    sts = MFXVideoCORE_SetFrameAllocator(s_->session, &s_->allocator);
    if (sts != MFX_ERR_NONE) return OpenFailed("SetFrameAllocator", sts);
    return true;
}

// Whether the runtime takes these parameters at their own size (it may adjust the rest).
bool QsvEncoder::Accepts(const QsvRequest& request) const {
    QsvParams p(request);
    const mfxStatus sts = MFXVideoENCODE_Query(s_->session, &p.video, &p.video);
    // Older runtimes don't refuse what the GPU can't do: they answer that the CPU would encode it.
    if (sts < MFX_ERR_NONE || sts == MFX_WRN_PARTIAL_ACCELERATION) return false;
    const mfxFrameInfo& f = p.video.mfx.FrameInfo;
    return f.CropW == request.width && f.CropH == request.height && f.Width >= f.CropW && f.Height >= f.CropH;
}

// The API has no call for the size range, so ask about sizes either side of one that works.
void QsvEncoder::FindSizeLimits(QsvRequest request) {
    constexpr uint32_t kWidth = 1280, kHeight = 720;
    const auto accepts = [&](uint32_t w, uint32_t h) {
        request.width  = w;
        request.height = h;
        return Accepts(request);
    };
    if (!accepts(kWidth, kHeight)) return;  // the size isn't what it refuses
    SizeRange r{kWidth, kHeight, kWidth, kHeight};
    for (uint32_t v : {16u, 32u, 64u, 96u, 128u, 144u, 160u, 192u, 256u, 320u, 480u})
        if (accepts(v, kHeight)) { r.min_width = v; break; }
    for (uint32_t v : {16u, 32u, 64u, 96u, 128u, 144u, 160u, 192u, 256u, 320u, 480u})
        if (accepts(kWidth, v)) { r.min_height = v; break; }
    for (uint32_t v : {16384u, 8192u, 4096u, 3840u, 2560u, 1920u})
        if (accepts(v, kHeight)) { r.max_width = v; break; }
    for (uint32_t v : {16384u, 8192u, 4096u, 2304u, 2160u, 1440u, 1088u})
        if (accepts(kWidth, v)) { r.max_height = v; break; }
    size_limits_ = r;
}

// What the mux writes into avcC, hvcC or av1C.
bool QsvEncoder::ReadSequenceParams() {
    uint8_t vps[kMaxHeaderBytes], sps[kMaxHeaderBytes], pps[kMaxHeaderBytes];
    mfxExtCodingOptionSPSPPS headers{};
    headers.Header     = {MFX_EXTBUFF_CODING_OPTION_SPSPPS, sizeof(headers)};
    headers.SPSBuffer  = sps;
    headers.SPSBufSize = sizeof(sps);
    headers.PPSBuffer  = pps;
    headers.PPSBufSize = sizeof(pps);
    mfxExtCodingOptionVPS vps_header{};
    vps_header.Header     = {MFX_EXTBUFF_CODING_OPTION_VPS, sizeof(vps_header)};
    vps_header.VPSBuffer  = vps;
    vps_header.VPSBufSize = sizeof(vps);
    mfxExtBuffer* ext[]   = {&headers.Header, &vps_header.Header};
    mfxVideoParam got{};
    got.ExtParam        = ext;
    got.NumExtParam     = codec_ == VideoCodec::HEVC ? 2 : 1;
    const mfxStatus sts = MFXVideoENCODE_GetVideoParam(s_->session, &got);
    if (sts < MFX_ERR_NONE) return OpenFailed("GetVideoParam(headers)", sts);

    sequence_params_.clear();
    if (codec_ == VideoCodec::HEVC) sequence_params_.assign(vps, vps + vps_header.VPSBufSize);
    sequence_params_.insert(sequence_params_.end(), sps, sps + headers.SPSBufSize);
    if (codec_ == VideoCodec::AV1) {
        // The runtime calls the sequence header OBU the SPS.
        uint32_t w = 0, h = 0;
        if (!Av1CodedSize(sequence_params_.data(), sequence_params_.size(), w, h))
            return OpenFailed("no AV1 sequence header");
        return true;
    }
    sequence_params_.insert(sequence_params_.end(), pps, pps + headers.PPSBufSize);
    if (!IsAnnexB(sequence_params_)) return OpenFailed("headers are not Annex B parameter sets");
    return true;
}

bool QsvEncoder::TryOpen(ID3D11Device* device, uint32_t w, uint32_t h, uint32_t fps, uint32_t bitrate_kbps,
                         uint32_t keyframe_sec, const EncoderOptions& options) {
    nonfatal_open_ = true;
    return Open(device, w, h, fps, bitrate_kbps, keyframe_sec, options);
}

bool QsvEncoder::Open(ID3D11Device* device, uint32_t w, uint32_t h, uint32_t fps, uint32_t bitrate_kbps,
                      uint32_t keyframe_sec, const EncoderOptions& options) {
    // ResolveOutputSize rounds the encode size down to even; 4:2:0 can't code (or crop) odd sizes.
    if ((w & 1) || (h & 1) || w == 0 || h == 0) return OpenFailed("odd or empty size");
    if (!OpenSession(device)) return false;

    DXGI_ADAPTER_DESC gpu{};
    const std::optional<QsvAdapterCaps> caps = AdapterDescOf(device, gpu) ? QsvAdapterCapsFor(gpu.AdapterLuid) : std::nullopt;

    // Whether the probe found the codec working and the GPU has it, asked with settings every encoder takes.
    codec_ = options.codec;
    if (codec_ != VideoCodec::H264) {
        const QsvRequest plain{codec_, 1280, 720, 30, 6000, 2, {}, MFX_TARGETUSAGE_BALANCED, api_major_, api_minor_};
        if ((codec_ == VideoCodec::AV1 && Av1UnsupportedForTest()) || (caps && !caps->For(codec_).Usable()) ||
            !Accepts(plain)) {
            Log::Info("quick sync        no %s on this GPU, encoding H.264", VideoCodecName(codec_));
            codec_ = VideoCodec::H264;
        }
    }

    const QsvRequest request{codec_, w, h, fps, bitrate_kbps, keyframe_sec, options,
                             QsvTargetUsageFor(options.preset, caps ? caps->For(codec_).balanced_us : 0, w, h, fps),
                             api_major_, api_minor_};
    if (!Accepts(request)) {
        FindSizeLimits(request);
        if (size_limits_ && (w < size_limits_->min_width || h < size_limits_->min_height ||
                             w > size_limits_->max_width || h > size_limits_->max_height)) {
            OpenFailed("size " + std::to_string(w) + "x" + std::to_string(h) + " outside " +
                       std::to_string(size_limits_->min_width) + "x" + std::to_string(size_limits_->min_height) + " to " +
                       std::to_string(size_limits_->max_width) + "x" + std::to_string(size_limits_->max_height));
            fault_code_ = kFaultSizeOutOfRange;
            return false;
        }
        // Not a size it names: fall through, and Query below says why.
    }

    QsvParams params(request);
    mfxStatus sts = MFXVideoENCODE_Query(s_->session, &params.video, &params.video);
    if (sts < MFX_ERR_NONE) return OpenFailed("MFXVideoENCODE_Query", sts);
    mfxFrameAllocRequest pool{};
    sts = MFXVideoENCODE_QueryIOSurf(s_->session, &params.video, &pool);
    if (sts < MFX_ERR_NONE) return OpenFailed("MFXVideoENCODE_QueryIOSurf", sts);
    sts = Session::Alloc(s_.get(), &pool, &s_->pool);
    if (sts != MFX_ERR_NONE) return OpenFailed("input frame pool", sts);
    sts = MFXVideoENCODE_Init(s_->session, &params.video);
    // A warning says a parameter was adjusted, except this one: the CPU would be encoding.
    if (sts < MFX_ERR_NONE || sts == MFX_WRN_PARTIAL_ACCELERATION) {
        if (s_->refused_fourcc)
            return OpenFailed("MFXVideoENCODE_Init asked for frame format " + std::to_string(s_->refused_fourcc), sts);
        return OpenFailed("MFXVideoENCODE_Init", sts);
    }

    mfxVideoParam opened{};
    sts = MFXVideoENCODE_GetVideoParam(s_->session, &opened);
    if (sts < MFX_ERR_NONE) return OpenFailed("MFXVideoENCODE_GetVideoParam", sts);
    if (opened.AsyncDepth != 1 || opened.mfx.GopRefDist != 1) return OpenFailed("the encoder would hold frames back");
    if (!ReadSequenceParams()) return false;

    // The runtime refuses a bitstream buffer smaller than its own (the rate control buffer); a frame
    // at a fixed quantizer is bounded only by its raw size.
    const size_t raw    = size_t{opened.mfx.FrameInfo.Width} * opened.mfx.FrameInfo.Height * 3 / 2;
    const size_t buffer = size_t{opened.mfx.BufferSizeInKB} * (std::max)(opened.mfx.BRCParamMultiplier, mfxU16{1}) * 1000;
    const size_t bytes  = (std::max)(raw, buffer);
    s_->bits.reset(new uint8_t[bytes]);
    s_->bitstream.Data      = s_->bits.get();
    s_->bitstream.MaxLength = static_cast<mfxU32>(bytes);

    HRESULT hr = converter_.Init(device, w, h);
    if (FAILED(hr)) return OpenFailed("NV12 converter:" + std::to_string(hr));
    s_->targets.resize(s_->pool.NumFrameActual);
    s_->surfaces.resize(s_->pool.NumFrameActual);
    for (size_t i = 0; i < s_->targets.size(); ++i) {
        hr = CreateNv12Target(device, static_cast<ID3D11Texture2D*>(s_->pool.mids[i]), s_->targets[i]);
        if (FAILED(hr)) return OpenFailed("CreateNv12Target:" + std::to_string(hr));
        s_->surfaces[i].Info       = params.video.mfx.FrameInfo;
        s_->surfaces[i].Data.MemId = s_->pool.mids[i];
    }

    Log::Info("quick sync        %s %ux%u @%u  %s  %u kbps  preset %s (target usage %u)  %s %u.%u", VideoCodecName(codec_),
              w, h, fps, options.rate_control.c_str(), bitrate_kbps, options.preset.c_str(), opened.mfx.TargetUsage,
              api_major_ < 2 ? "Media SDK" : "VPL", api_major_, api_minor_);
    return true;
}

bool QsvEncoder::RegisterSlot(ID3D11Texture2D* tex, uint32_t, uint32_t) {
    if (!tex) return OpenFailed("RegisterSlot: null texture");
    winrt::com_ptr<ID3D11ShaderResourceView> srv;
    const HRESULT hr = s_->device->CreateShaderResourceView(tex, nullptr, srv.put());
    if (FAILED(hr)) return OpenFailed("CreateShaderResourceView(slot):" + std::to_string(hr));
    srvs_.push_back(std::move(srv));
    return true;
}

IVideoEncoder::AccessUnit QsvEncoder::EncodeSlot(uint32_t slot, uint32_t, uint32_t, uint64_t timestamp) {
    if (slot >= srvs_.size()) return Fault("EncodeSlot: slot not registered", MFX_ERR_NONE);
    Session& s    = *s_;
    size_t   free = 0;
    while (free < s.surfaces.size() && s.surfaces[free].Data.Locked) ++free;
    if (free == s.surfaces.size()) return Fault("every input frame is still in use", MFX_ERR_NONE);

    // Held for the draw only: the runtime takes the same lock from its own threads.
    s.multithread->Enter();
    converter_.Draw(s.context.get(), srvs_[slot].get(), s.targets[free]);
    s.multithread->Leave();

    mfxFrameSurface1& surface = s.surfaces[free];
    surface.Data.TimeStamp    = timestamp;
    s.bitstream.DataOffset    = 0;
    s.bitstream.DataLength    = 0;

    const int64_t asked = QpcNow();
    mfxSyncPoint  sync  = nullptr;
    mfxStatus     sts   = MFXVideoENCODE_EncodeFrameAsync(s.session, nullptr, &surface, &s.bitstream, &sync);
    while (sts == MFX_WRN_DEVICE_BUSY && MsSince(asked) < kLateFrameBudgetMs) {
        Sleep(1);
        sts = MFXVideoENCODE_EncodeFrameAsync(s.session, nullptr, &surface, &s.bitstream, &sync);
    }
    // MFX_ERR_MORE_DATA would mean the encoder is holding frames, which these parameters rule out.
    if (sts < MFX_ERR_NONE || !sync) return Fault("EncodeFrameAsync", sts);
    s.pending = sync;

    // Other work on the same GPU can hold a frame past one wait. Waiting for it costs a stall the
    // pacer resyncs over; a fault costs a rebuild, and a save afterwards loses everything before it.
    sts = MFXVideoCORE_SyncOperation(s.session, sync, kSyncWaitMs);
    if (sts == MFX_WRN_IN_EXECUTION) {
        while (sts == MFX_WRN_IN_EXECUTION && MsSince(asked) < kLateFrameBudgetMs)
            sts = MFXVideoCORE_SyncOperation(s.session, sync, kSyncWaitMs);
        if (sts == MFX_ERR_NONE) {
            const int64_t waited_ms = MsSince(asked);
            late_frames_.fetch_add(1, std::memory_order_relaxed);
            if (waited_ms > longest_wait_ms_.load(std::memory_order_relaxed))
                longest_wait_ms_.store(waited_ms, std::memory_order_relaxed);
        }
    }
    if (sts != MFX_WRN_IN_EXECUTION) s.pending = nullptr;
    if (sts != MFX_ERR_NONE) return Fault("SyncOperation", sts);

    if (s.bitstream.TimeStamp != timestamp) {
        // An AU for another frame: every later one would be paired with the wrong tick.
        Fault("access unit tick mismatch", MFX_ERR_NONE);
        fault_reason_ += "  got " + std::to_string(s.bitstream.TimeStamp) + " for " + std::to_string(timestamp);
        return AccessUnit{.ok = false};
    }
    AccessUnit au;
    au.data        = s.bitstream.Data + s.bitstream.DataOffset;
    au.size        = s.bitstream.DataLength;
    au.is_keyframe = (s.bitstream.FrameType & MFX_FRAMETYPE_IDR) != 0;
    if (codec_ == VideoCodec::AV1 && !av1_checked_) {
        // A runtime that wraps frames in IVF headers would corrupt every save.
        std::vector<uint8_t> sample;
        if (!FilterAv1Sample(au.data, au.size, sample) || !Av1SampleWellFormed(sample.data(), sample.size()))
            return Fault("AV1 access unit is not OBUs", MFX_ERR_NONE);
        av1_checked_ = true;
    }
    return au;
}

void QsvEncoder::Close() {
    if (s_) {
        // Same rule as AmfEncoder::Close: tearing an encoder down while its frame is stuck on the GPU,
        // or after the device went away, can crash inside the driver. Leak it instead, whole: the
        // runtime may still write to the bitstream buffer and call the allocator.
        HRESULT removed = s_->device->GetDeviceRemovedReason();
        if (removed == S_OK && s_->pending) {
            if (MFXVideoCORE_SyncOperation(s_->session, s_->pending, kCloseWaitMs) != MFX_WRN_IN_EXECUTION)
                s_->pending = nullptr;
            removed = s_->device->GetDeviceRemovedReason();
        }
        const char* why = removed != S_OK ? "device_removed" : s_->pending ? "frame_never_returned" : nullptr;
        if (why && s_->session) {
            const uint32_t total = NoteEncoderLeaked();
            Log::Warn("quick sync        %s (hr=0x%08lX): leaking the encoder instead of closing it  leaked=%u", why,
                      static_cast<unsigned long>(removed), total);
            char hr[16];
            std::snprintf(hr, sizeof hr, "0x%08lX", static_cast<unsigned long>(removed));
            crash_upload::ReportError(crash_upload::ErrorKind::Encoder, std::string("leaked:") + why, "Quick Sync",
                                      "encoder leaked instead of terminated", std::nullopt,
                                      {{"leaked_sessions", std::to_string(total)}, {"removed_reason", hr}});
            (void)s_.release();
        }
        s_.reset();
    }
    srvs_.clear();
    converter_ = {};
}

}  // namespace ombra
