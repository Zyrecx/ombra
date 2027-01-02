#include "ombra/qsv_probe.h"

#include "ombra/av1.h"
#include "ombra/child_process.h"
#include "ombra/encode_target.h"
#include "ombra/log.h"
#include "ombra/probe_cache.h"
#include "ombra/qsv_encoder.h"
#include "ombra/util.h"

#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>

namespace ombra {

namespace {

// The child's deadlines (EndChildWhenStuck), and the parent's (longer, so the child's report of a hang
// wins when it can). A healthy run takes 0.6 to 1.1 s on a 10th gen iGPU. A PC busy starting up was
// seen spending ~3.4 s from launch to the first encoder open, through steps that are single blocking
// calls (device, runtime, open). A step may take 6 s, longer than QsvEncoder waits for a frame
// (kLateFrameBudgetMs plus one blocking ask): a codec whose frame never comes then fails alone instead
// of taking the whole probe with it. One that keeps moving may run to 12 s.
constexpr DWORD kChildStallMs    = 6000;
constexpr DWORD kChildCapMs      = 12000;
constexpr DWORD kParentTimeoutMs = 13500;
// The child's "error=" values the parent tells apart.
constexpr char kChildTimedOut[] = "timed out";
constexpr char kChildNoGpu[]    = "no Intel GPU";

constexpr VideoCodec kCodecs[] = {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1};

constexpr uint32_t kWidth = 1920, kHeight = 1080;
constexpr uint32_t kFrames = 6;   // the first pays for uploads and setup, the rest are timed
constexpr uint32_t kScroll = 16;  // pixels per frame
constexpr uint32_t kBlock  = 120;
constexpr uint32_t kCols = kWidth / kBlock, kRows = kHeight / kBlock;
// How far a block's mean may be from the source's, in 8-bit steps. A picture one frame old or with
// another colour matrix is further off in some block.
constexpr double kTolerance = 6;

constexpr struct {
    QsvCodecState state;
    const char*   name;
} kStates[] = {
    {QsvCodecState::kOk, "ok"},
    {QsvCodecState::kUnverified, "unverified"},
    {QsvCodecState::kUnsupported, "unsupported"},
    {QsvCodecState::kFailed, "failed"},
};

struct Yuv {
    double y = 0, u = 0, v = 0;
};
using BlockMeans = std::array<Yuv, kCols * kRows>;

// Coloured squares under noise, scrolling left: every frame has real motion for the encoder, and block
// means that tell it from its neighbours.
class TestPicture {
public:
    TestPicture() : bgra_(size_t{kStride} * kHeight * 4) {
        uint32_t   state = 0x9E3779B9;
        const auto next  = [&state] {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        };
        std::array<uint8_t, (kStride / kBlock + 1) * kRows * 3> colours;
        for (uint8_t& c : colours) c = static_cast<uint8_t>(40 + next() % 176);
        for (uint32_t y = 0; y < kHeight; ++y)
            for (uint32_t x = 0; x < kStride; ++x) {
                const uint8_t* colour = &colours[((y / kBlock) * (kStride / kBlock + 1) + x / kBlock) * 3];
                uint8_t*       px     = &bgra_[(size_t{y} * kStride + x) * 4];
                const uint32_t noise  = next();
                for (int c = 0; c < 3; ++c)
                    px[c] = static_cast<uint8_t>(colour[c] + static_cast<int>((noise >> (c * 8)) & 63) - 32);
                px[3] = 255;
            }
    }

    const uint8_t* Frame(uint32_t i) const { return &bgra_[size_t{i} * kScroll * 4]; }
    static constexpr uint32_t Pitch() { return kStride * 4; }

    // What each block averages to in BT.709 limited range.
    BlockMeans Means(uint32_t frame) const {
        BlockMeans means;
        for (uint32_t b = 0; b < means.size(); ++b) {
            uint64_t sum[3] = {};
            for (uint32_t y = 0; y < kBlock; ++y) {
                const uint8_t* px = Frame(frame) + size_t{b / kCols * kBlock + y} * Pitch() + size_t{b % kCols} * kBlock * 4;
                for (uint32_t x = 0; x < kBlock; ++x, px += 4)
                    for (int c = 0; c < 3; ++c) sum[c] += px[c];
            }
            const double n = double{kBlock} * kBlock * 255;
            const double blue = sum[0] / n, green = sum[1] / n, red = sum[2] / n;
            const double luma = 0.2126 * red + 0.7152 * green + 0.0722 * blue;
            means[b] = {16 + 219 * luma, 128 + 224 * (blue - luma) / 1.8556, 128 + 224 * (red - luma) / 1.5748};
        }
        return means;
    }

private:
    static constexpr uint32_t kStride = kWidth + kFrames * kScroll;
    std::vector<uint8_t>      bgra_;
};

// The largest difference between a decoded frame's block means and the source's.
double WorstDifference(const mfxFrameSurface1& frame, const BlockMeans& want) {
    const size_t   pitch = (size_t{frame.Data.PitchHigh} << 16) | frame.Data.PitchLow;
    const uint8_t* luma   = frame.Data.Y + frame.Info.CropY * pitch + frame.Info.CropX;
    const uint8_t* chroma = frame.Data.UV + frame.Info.CropY / 2 * pitch + (frame.Info.CropX & ~1);
    double         worst  = 0;
    for (uint32_t b = 0; b < want.size(); ++b) {
        const size_t left = size_t{b % kCols} * kBlock, top = size_t{b / kCols} * kBlock;
        uint64_t     y = 0, u = 0, v = 0;
        for (uint32_t row = 0; row < kBlock; ++row) {
            const uint8_t* px = luma + (top + row) * pitch + left;
            for (uint32_t x = 0; x < kBlock; ++x) y += px[x];
        }
        for (uint32_t row = 0; row < kBlock / 2; ++row) {
            const uint8_t* px = chroma + (top / 2 + row) * pitch + left;
            for (uint32_t x = 0; x < kBlock; x += 2) {
                u += px[x];
                v += px[x + 1];
            }
        }
        const double n = double{kBlock} * kBlock;
        worst = (std::max)({worst, std::abs(y / n - want[b].y), std::abs(u / (n / 4) - want[b].u),
                            std::abs(v / (n / 4) - want[b].v)});
    }
    return worst;
}

struct Verdict {
    QsvCodecState state = QsvCodecState::kOk;
    std::string   detail;
};

Verdict Failed(const char* step, int status) {
    return {QsvCodecState::kFailed, std::string(step) + ":" + std::to_string(status)};
}

// Decodes `frames` on the same GPU and compares each with its source. Output in system memory, so the
// runtime keeps its own working surfaces and needs no allocator from us.
Verdict DecodeAndCompare(mfxSession session, VideoCodec codec, std::vector<std::vector<uint8_t>>& frames,
                         const std::vector<BlockMeans>& want) {
    const auto no_decoder = [](mfxStatus s) { return s == MFX_ERR_UNSUPPORTED || s == MFX_WRN_PARTIAL_ACCELERATION; };
    const Verdict unverified{QsvCodecState::kUnverified, "no decoder to check it with"};

    const auto bitstream = [&frames](size_t i) {
        mfxBitstream bs{};
        bs.Data       = frames[i].data();
        bs.DataLength = bs.MaxLength = static_cast<mfxU32>(frames[i].size());
        bs.DataFlag   = MFX_BITSTREAM_COMPLETE_FRAME;
        bs.TimeStamp  = i;
        return bs;
    };
    mfxVideoParam par{};
    par.mfx.CodecId      = QsvCodecId(codec);
    par.IOPattern        = MFX_IOPATTERN_OUT_SYSTEM_MEMORY;
    par.AsyncDepth       = 1;
    mfxBitstream  header = bitstream(0);
    mfxStatus     sts    = MFXVideoDECODE_DecodeHeader(session, &header, &par);
    if (no_decoder(sts)) return unverified;
    if (sts < MFX_ERR_NONE) return Failed("DecodeHeader", sts);
    const mfxFrameInfo info = par.mfx.FrameInfo;
    // AV1 may code a padded picture, which the caller reports; the others crop to the size asked for.
    if (info.CropW < kWidth || info.CropH < kHeight ||
        (codec != VideoCodec::AV1 && (info.CropW != kWidth || info.CropH != kHeight)))
        return {QsvCodecState::kFailed, "decoded size " + std::to_string(info.CropW) + "x" + std::to_string(info.CropH)};

    mfxVideoParam checked = par;
    sts                   = MFXVideoDECODE_Query(session, &checked, &checked);
    if (no_decoder(sts)) return unverified;
    mfxFrameAllocRequest request{};
    sts = MFXVideoDECODE_QueryIOSurf(session, &par, &request);
    if (no_decoder(sts)) return unverified;
    if (sts < MFX_ERR_NONE) return Failed("DECODE_QueryIOSurf", sts);
    sts = MFXVideoDECODE_Init(session, &par);
    const struct Closer {
        mfxSession session;
        ~Closer() { MFXVideoDECODE_Close(session); }
    } closer{session};
    if (no_decoder(sts)) return unverified;
    if (sts < MFX_ERR_NONE) return Failed("DECODE_Init", sts);

    const size_t pitch = (size_t{request.Info.Width} + 63) & ~size_t{63};
    const size_t rows  = request.Info.Height;
    std::vector<std::vector<uint8_t>> memory(request.NumFrameSuggested + size_t{1});
    std::vector<mfxFrameSurface1>     surfaces(memory.size());
    for (size_t i = 0; i < memory.size(); ++i) {
        memory[i].resize(pitch * rows * 3 / 2);
        surfaces[i].Info           = request.Info;
        surfaces[i].Data.Y         = memory[i].data();
        surfaces[i].Data.UV        = memory[i].data() + pitch * rows;
        surfaces[i].Data.PitchLow  = static_cast<mfxU16>(pitch);
        surfaces[i].Data.PitchHigh = static_cast<mfxU16>(pitch >> 16);
    }

    size_t shown = 0;
    double worst = 0;
    // One round per frame, then one with no input that brings out what the decoder still holds. The
    // child's deadline bounds the waits.
    for (size_t i = 0; i <= frames.size(); ++i) {
        const bool   drain = i == frames.size();
        mfxBitstream bs    = drain ? mfxBitstream{} : bitstream(i);
        while (drain || bs.DataLength > 0) {
            const auto work = std::find_if(surfaces.begin(), surfaces.end(),
                                           [](const mfxFrameSurface1& s) { return s.Data.Locked == 0; });
            if (work == surfaces.end()) return Failed("decoder holds every surface", 0);
            mfxFrameSurface1* out  = nullptr;
            mfxSyncPoint      sync = nullptr;
            sts = MFXVideoDECODE_DecodeFrameAsync(session, drain ? nullptr : &bs, &*work, &out, &sync);
            if (sts == MFX_ERR_MORE_DATA) break;
            if (sts == MFX_WRN_DEVICE_BUSY) Sleep(1);
            else if (sts < MFX_ERR_NONE && sts != MFX_ERR_MORE_SURFACE) return Failed("DecodeFrameAsync", sts);
            if (!sync || !out) continue;
            do sts = MFXVideoCORE_SyncOperation(session, sync, 500);
            while (sts == MFX_WRN_IN_EXECUTION);
            if (sts != MFX_ERR_NONE) return Failed("decoder SyncOperation", sts);
            if (out->Data.Corrupted) return Failed("decoder reports corruption", out->Data.Corrupted);
            if (shown == frames.size()) return Failed("more pictures than frames", 0);
            worst = (std::max)(worst, WorstDifference(*out, want[shown++]));
            ChildProgress();
        }
    }
    if (shown != frames.size()) return Failed("pictures decoded", static_cast<int>(shown));
    char detail[64];
    std::snprintf(detail, sizeof(detail), "%s %.1f", worst > kTolerance ? "wrong picture, off by" : "off by", worst);
    return {worst > kTolerance ? QsvCodecState::kFailed : QsvCodecState::kOk, detail};
}

QsvCodecCaps ProbeCodec(ID3D11Device* device, mfxSession decoder, VideoCodec codec,
                        const std::vector<winrt::com_ptr<ID3D11Texture2D>>& pictures, const std::vector<BlockMeans>& want) {
    const std::string key = VideoCodecName(codec);
    QsvCodecCaps      caps;
    const auto        encoder_failed = [&caps](const QsvEncoder& e) {
        caps.state  = QsvCodecState::kFailed;
        caps.detail = e.FaultCode();
        return caps;
    };

    ChildStep(key + " open");
    QsvEncoder     encoder;
    EncoderOptions options;
    options.codec = codec;
    if (!encoder.TryOpen(device, kWidth, kHeight, 60, 20000, 2, options)) return encoder_failed(encoder);
    if (encoder.Codec() != codec) {
        caps.state = QsvCodecState::kUnsupported;
        return caps;
    }
    for (const auto& picture : pictures)
        if (!encoder.RegisterSlot(picture.get(), kWidth, kHeight)) return encoder_failed(encoder);

    ChildStep(key + " encode");
    std::vector<std::vector<uint8_t>> frames;
    std::vector<int64_t>              ticks;
    for (uint32_t i = 0; i < kFrames; ++i) {
        const int64_t                   started = QpcNow();
        const IVideoEncoder::AccessUnit au      = encoder.EncodeSlot(i, kWidth, kHeight, i);
        if (i > 0) ticks.push_back(QpcNow() - started);
        if (!au.ok) return encoder_failed(encoder);
        if (au.size == 0 || au.is_keyframe != (i == 0)) {
            const Verdict v = Failed(au.size == 0 ? "empty frame" : "wrong key frame flag", static_cast<int>(i));
            caps.state      = v.state;
            caps.detail     = v.detail;
            return caps;
        }
        frames.emplace_back(au.data, au.data + au.size);
        encoder.UnlockLast();
        ChildProgress();
    }
    std::nth_element(ticks.begin(), ticks.begin() + ticks.size() / 2, ticks.end());
    caps.balanced_us = static_cast<uint32_t>((std::max)(int64_t{1}, ticks[ticks.size() / 2] * 1000000 / QpcFrequency()));
    uint32_t coded_w = kWidth, coded_h = kHeight;
    if (codec == VideoCodec::AV1)
        Av1CodedSize(encoder.SequenceParams().data(), encoder.SequenceParams().size(), coded_w, coded_h);
    ChildStep(key + " close");
    encoder.Close();

    ChildStep(key + " decode");
    const Verdict v = DecodeAndCompare(decoder, codec, frames, want);
    caps.state      = v.state;
    caps.detail     = v.detail;
    if (coded_w != kWidth || coded_h != kHeight) {
        caps.coded_w = coded_w;
        caps.coded_h = coded_h;
    }
    return caps;
}

void ProbeAdapter(IDXGIAdapter1* adapter, const DXGI_ADAPTER_DESC1& desc, const TestPicture& picture,
                  const std::vector<BlockMeans>& want) {
    char id[40];
    std::snprintf(id, sizeof(id), "adapter=%016llx", static_cast<unsigned long long>(LuidToU64(desc.AdapterLuid)));
    const auto h264 = [](QsvCodecState state, std::string detail) {
        WriteChildLine(FormatQsvCodec(VideoCodec::H264, {state, 0, std::move(detail)}));
    };

    ChildStep("device");
    winrt::com_ptr<ID3D11Device> device;
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, device.put(), nullptr, nullptr);
    std::vector<winrt::com_ptr<ID3D11Texture2D>> pictures(kFrames);
    for (uint32_t i = 0; SUCCEEDED(hr) && i < kFrames; ++i) {
        const CD3D11_TEXTURE2D_DESC  td(DXGI_FORMAT_B8G8R8A8_UNORM, kWidth, kHeight, 1, 1, D3D11_BIND_SHADER_RESOURCE);
        const D3D11_SUBRESOURCE_DATA data{picture.Frame(i), TestPicture::Pitch(), 0};
        hr = device->CreateTexture2D(&td, &data, pictures[i].put());
    }
    if (FAILED(hr)) {
        WriteChildLine(id);
        return h264(QsvCodecState::kFailed, "D3D11:" + std::to_string(hr));
    }
    if (const auto mt = device.try_as<ID3D11Multithread>()) mt->SetMultithreadProtected(TRUE);

    ChildStep("runtime");
    struct Decoder : QsvSession {
        ~Decoder() { Close(); }
    } decoder;
    std::string what;
    mfxStatus   sts = MFX_ERR_NONE;
    if (!decoder.Open(device.get(), what, sts)) {
        WriteChildLine(id);
        // The dispatcher's answer for a GPU whose driver brings no runtime.
        if (what == "MFXCreateSession" && (sts == MFX_ERR_NOT_FOUND || sts == MFX_ERR_UNSUPPORTED))
            return h264(QsvCodecState::kUnsupported, "no Quick Sync runtime in the driver");
        return h264(QsvCodecState::kFailed, what + ":" + std::to_string(sts));
    }
    WriteChildLine(std::string(id) + " runtime=" + std::to_string(decoder.version.Major) + "." +
                   std::to_string(decoder.version.Minor));

    // Preset p4 gives TargetUsage 4 only on a GPU known to be fast enough, so say it is.
    QsvAdapterCaps assumed;
    assumed.luid = desc.AdapterLuid;
    for (VideoCodec codec : kCodecs) assumed.For(codec) = {QsvCodecState::kOk, 1, {}};
    SetQsvAdapterCaps({assumed});
    for (VideoCodec codec : kCodecs)
        WriteChildLine(FormatQsvCodec(codec, ProbeCodec(device.get(), decoder.session, codec, pictures, want)));
    ChildStep("runtime close");
}

}  // namespace

std::string FormatQsvCodec(VideoCodec codec, const QsvCodecCaps& caps) {
    std::string line = std::string(VideoCodecName(codec)) + "=";
    for (const auto& s : kStates)
        if (s.state == caps.state) line += s.name;
    if (caps.balanced_us) line += " us=" + std::to_string(caps.balanced_us);
    if (caps.coded_w) line += " coded=" + std::to_string(caps.coded_w) + "x" + std::to_string(caps.coded_h);
    if (!caps.detail.empty()) line += " " + caps.detail;
    return line;
}

QsvProbeResult ParseQsvProbeOutput(const std::string& text) {
    QsvProbeResult r;
    r.ran = true;
    std::istringstream in(text);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "error") {
            if (r.error.empty()) {
                r.error = value;
                r.fault = value == kChildTimedOut ? QsvProbeFault::kHung
                          : value == kChildNoGpu  ? QsvProbeFault::kNoGpu
                                                  : QsvProbeFault::kChild;
            }
        } else if (key == "try") {
            r.step            = value;
            r.step_started_ms = -1;
            r.frames_done     = 0;
        } else if (key == "step_ms") {
            r.step_started_ms = std::strtol(value.c_str(), nullptr, 10);
        } else if (key == "frames") {
            r.frames_done = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (key == "timeout") {
            r.timeout = value;
        } else if (key == "adapter") {
            QsvAdapterCaps a;
            a.luid              = U64ToLuid(std::strtoull(value.c_str(), nullptr, 16));
            const auto runtime  = value.find(" runtime=");
            if (runtime != std::string::npos) a.runtime = value.substr(runtime + 9);
            r.adapters.push_back(std::move(a));
        } else if (!r.adapters.empty()) {
            for (VideoCodec codec : kCodecs) {
                if (key != VideoCodecName(codec)) continue;
                QsvCodecCaps&      caps = r.adapters.back().For(codec);
                std::istringstream fields(value);
                std::string        state;
                fields >> state;
                for (const auto& s : kStates)
                    if (state == s.name) caps.state = s.state;
                std::getline(fields >> std::ws, caps.detail);
                // Then "us=N" and "coded=WxH", in FormatQsvCodec's order, each optional.
                auto take = [&](const char* prefix) -> const char* {
                    const size_t n = std::strlen(prefix);
                    if (caps.detail.compare(0, n, prefix) != 0) return nullptr;
                    return caps.detail.c_str() + n;
                };
                auto drop_token = [&] {
                    const auto space = caps.detail.find(' ');
                    caps.detail      = space == std::string::npos ? std::string() : caps.detail.substr(space + 1);
                };
                if (const char* v = take("us=")) {
                    caps.balanced_us = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
                    drop_token();
                }
                if (const char* v = take("coded=")) {
                    char* end    = nullptr;
                    caps.coded_w = static_cast<uint32_t>(std::strtoul(v, &end, 10));
                    caps.coded_h = *end == 'x' ? static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 10)) : 0;
                    if (!caps.coded_h) caps.coded_w = 0;
                    drop_token();
                }
            }
            // QsvEncoder aligns its frames to 16: an AV1 picture that came back bigger was padded to
            // that. One that came back exact means the driver codes the crop, at any size.
            QsvAdapterCaps& a = r.adapters.back();
            if (key == VideoCodecName(VideoCodec::AV1) && a.av1.Usable() && a.av1.coded_w)
                a.av1_align_w = a.av1_align_h = 16;
        }
    }
    return r;
}

QsvProbeResult FinishQsvProbe(const std::string& output, bool timed_out, unsigned long exit_code) {
    QsvProbeResult result = ParseQsvProbeOutput(output);
    if (result.error.empty()) {
        if (timed_out) {
            result.fault = QsvProbeFault::kHung;
            result.error = "probe process hung";
        } else if (exit_code != 0) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "probe process died (exit 0x%08lX)", exit_code);
            result.fault = QsvProbeFault::kDied;
            result.error = buf;
        } else if (result.adapters.empty()) {
            result.fault = QsvProbeFault::kNoGpu;
            result.error = "probe reported no Intel GPU";
        }
    }
    // A driver that hung or crashed once isn't trusted with what it did before that.
    if (!result.error.empty()) result.adapters.clear();
    else result.step.clear();
    return result;
}

std::vector<std::string> DescribeQsvProbe(const QsvProbeResult& result) {
    if (!result.ran) return {"no Intel GPU"};
    if (!result.error.empty())
        return {"unusable: " + result.error + (result.step.empty() ? "" : " at " + result.step)};
    std::vector<std::string> lines;
    for (const auto& a : result.adapters) {
        char luid[32];
        std::snprintf(luid, sizeof(luid), "LUID=0x%016llx", static_cast<unsigned long long>(LuidToU64(a.luid)));
        std::string line = std::string(luid) + "  runtime " + (a.runtime.empty() ? "none" : a.runtime);
        for (VideoCodec codec : kCodecs)
            if (a.For(codec).state != QsvCodecState::kUntested) line += "  " + FormatQsvCodec(codec, a.For(codec));
        lines.push_back(std::move(line));
    }
    return lines;
}

std::vector<QsvProbeFailure> QsvProbeFailures(const QsvProbeResult& result) {
    std::vector<QsvProbeFailure> failures;
    if (!result.ran || result.kept) return failures;  // a kept answer's failures were reported when it ran
    if (!result.error.empty()) {
        // "hevc encode" -> "hevc_encode": the child's step names are ours and fixed.
        std::string step = result.step.empty() ? "start" : result.step;
        std::replace(step.begin(), step.end(), ' ', '_');
        decltype(QsvProbeFailure::context) context = {{"error", result.error},
                                                      {"elapsed_ms", std::to_string(result.elapsed_ms)}};
        // Where the time went: a step that started late and stalled, or a slow PC still moving at the cap.
        if (result.step_started_ms >= 0) {
            context.push_back({"step_started_ms", std::to_string(result.step_started_ms)});
            context.push_back({"frames_done", std::to_string(result.frames_done)});
        }
        if (!result.timeout.empty()) context.push_back({"timeout", result.timeout});
        switch (result.fault) {
        case QsvProbeFault::kLaunch:
            failures.push_back({"qsv_probe_launch", "Quick Sync probe couldn't start", context});
            break;
        case QsvProbeFault::kNoGpu:
            failures.push_back({"qsv_probe_no_gpu", "Quick Sync probe found no Intel GPU", context});
            break;
        case QsvProbeFault::kHung:
            failures.push_back({"qsv_probe_hung:" + step, "Quick Sync probe hung", context});
            break;
        case QsvProbeFault::kDied:
            failures.push_back({"qsv_probe_died:" + step, "Quick Sync probe died", context});
            break;
        case QsvProbeFault::kChild:
        case QsvProbeFault::kNone:
            failures.push_back({"qsv_probe_error:" + step, "Quick Sync probe failed", context});
            break;
        }
        return failures;
    }
    for (size_t i = 0; i < result.adapters.size(); ++i) {
        const QsvAdapterCaps& a = result.adapters[i];
        for (VideoCodec codec : kCodecs) {
            const QsvCodecCaps& caps = a.For(codec);
            if (caps.state != QsvCodecState::kFailed) continue;
            const std::string name = VideoCodecName(codec);
            failures.push_back({"qsv_probe_failed:" + name, "Quick Sync " + name + " failed its self-test",
                                {{"detail", caps.detail}, {"runtime", a.runtime}, {"adapter", std::to_string(i)}}});
        }
    }
    return failures;
}

int RunQsvProbeChild() {
    // A crash ends the process at once instead of leaving it behind an error dialog.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // keeps the encoder's log lines in order with ours
    EndChildWhenStuck(kChildStallMs, kChildCapMs, std::string("error=") + kChildTimedOut);

    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
        WriteChildLine("error=CreateDXGIFactory1 failed");
        return 0;
    }
    std::unique_ptr<TestPicture> picture;
    std::vector<BlockMeans>      want;
    for (UINT i = 0;; ++i) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, adapter.put()) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != kVendorIntel || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            continue;
        if (!picture) {
            picture = std::make_unique<TestPicture>();
            for (uint32_t f = 0; f < kFrames; ++f) want.push_back(picture->Means(f));
        }
        ProbeAdapter(adapter.get(), desc, *picture, want);
    }
    if (!picture) WriteChildLine(std::string("error=") + kChildNoGpu);
    return 0;
}

std::vector<std::string> FormatQsvAdapter(const QsvAdapterCaps& caps) {
    char id[40];
    std::snprintf(id, sizeof(id), "adapter=%016llx", static_cast<unsigned long long>(LuidToU64(caps.luid)));
    std::vector<std::string> lines{std::string(id) + (caps.runtime.empty() ? "" : " runtime=" + caps.runtime)};
    for (VideoCodec codec : kCodecs)
        if (caps.For(codec).state != QsvCodecState::kUntested) lines.push_back(FormatQsvCodec(codec, caps.For(codec)));
    return lines;
}

QsvProbeResult ProbeQsvOutOfProcess(bool use_kept) {
    const std::vector<ProbeGpu> gpus = ProbeGpus(kVendorIntel);
    if (gpus.empty()) return {};

    QsvProbeResult result;
    if (const auto kept = KeptProbeFor("qsv", gpus, use_kept)) {
        result      = FinishQsvProbe(*kept, false, 0);
        result.kept = true;
        for (const auto& line : DescribeQsvProbe(result))
            Log::Info("quick sync probe  %s  (kept from an earlier start)", line.c_str());
        return result;
    }
    const ChildRun run = RunThisExe({L"qsvprobe"}, nullptr, kParentTimeoutMs);
    if (run.error.empty()) {
        result = FinishQsvProbe(run.output, run.timed_out, run.exit_code);
    } else {
        result.ran   = true;
        result.fault = QsvProbeFault::kLaunch;
        result.error = run.error;
    }
    result.elapsed_ms = run.elapsed_ms;
    for (const auto& line : DescribeQsvProbe(result))
        Log::Info("quick sync probe  %s  (%lu ms)", line.c_str(), static_cast<unsigned long>(result.elapsed_ms));
    // A failed run also drops an earlier pass for these GPUs.
    std::vector<ProbePass> passed;
    for (const auto& a : result.adapters)
        if (ProbePassed(a)) passed.push_back({a.luid, FormatQsvAdapter(a)});
    KeepPassedProbe("qsv", gpus, passed);
    return result;
}

}  // namespace ombra
