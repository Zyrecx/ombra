// Real NVENC without capture: solid colours drawn into a D3D11 texture must decode back to those
// colours, and the stream must say how to decode them (BT.709, limited range). This is the check
// colortest left to a person looking at a file.
//
// "gpu" suite: runs only with `ombra-tests --gpu`.

#include <doctest/doctest.h>

#include "support/amf_caps.h"
#include "support/media_probe.h"
#include "support/nvenc_caps.h"
#include "support/process.h"
#include "support/test_env.h"

#include "ombra/amf_encoder.h"
#include "ombra/av1.h"
#include "ombra/capture.h"
#include "ombra/config.h"
#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/encoder_health.h"
#include "ombra/hevc.h"
#include "ombra/mux.h"
#include "ombra/nvenc.h"
#include "ombra/x264_encoder.h"

#include <optional>
#include "ombra/util.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <inspectable.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

// The NVENC adapter, however this machine's topology enumerates.
EncodeAdapter NvidiaAdapter() {
    auto picked = PickEncodeAdapter(EnumerateAdapters(nullptr), "nvidia", {});
    REQUIRE_MESSAGE(picked.has_value(), "no NVIDIA adapter");
    REQUIRE(picked->backend == EncoderBackend::Nvenc);
    return *picked;
}

// The AMD adapter, or nullopt when this machine has none. AMF runs in-process here: the engine's
// out-of-process probe guards a resident recorder, not a test run someone is watching.
std::optional<EncodeAdapter> AmdAdapter() {
    auto picked = PickEncodeAdapter(EnumerateAdapters(nullptr), "amd", {AllAmdH264Caps()});
    if (!picked || picked->backend != EncoderBackend::Amf) return std::nullopt;
    return picked;
}

// The Intel adapter whose Quick Sync encoder takes `codec`, or nullopt. In-process, as AMF above.
std::optional<EncodeAdapter> IntelAdapter(VideoCodec codec = VideoCodec::H264) {
    for (const auto& a : EnumerateAdapters(nullptr)) {
        if (a.vendor_id != kVendorIntel || a.software) continue;
        const EncodeAdapter                 intel{EncoderBackend::Qsv, a.luid, a.description};
        winrt::com_ptr<ID3D11Device>        device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        std::string                         error;
        REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(a.luid, device, context, error), error);
        EncoderOptions opts;
        opts.codec         = codec;
        const auto encoder = CreateVideoEncoder(intel.backend);
        REQUIRE_MESSAGE(encoder->TryOpen(device.get(), 1280, 720, 30, 4000, 1, opts), encoder->FaultReason());
        if (encoder->Codec() == codec) return intel;
    }
    return std::nullopt;
}

// The CPU encoder on WARP, the software rasterizer: the NV12 shaders, the readback and x264 run with
// no GPU at all, so these tests are in the default suite.
EncodeAdapter WarpCpuAdapter() {
    for (const auto& a : EnumerateAdapters(nullptr))
        if (a.software) return EncodeAdapter{EncoderBackend::X264, a.luid, a.description};
    FAIL("no software (WARP) adapter");
    return {};
}

struct Colour {
    const char* name;
    uint8_t     r, g, b;
};

// Mean of one BGRA channel (0 = B, 1 = G, 2 = R) over a centred 64x64 block.
double CentreMean(const VideoBgra& video, size_t frame, int channel) {
    constexpr uint32_t kBlock = 64;
    const uint32_t     x0     = (video.width - kBlock) / 2;
    const uint32_t     y0     = (video.height - kBlock) / 2;
    const uint8_t*     px     = video.Frame(frame);
    double             sum    = 0;
    for (uint32_t y = y0; y < y0 + kBlock; ++y)
        for (uint32_t x = x0; x < x0 + kBlock; ++x) sum += px[(size_t(y) * video.width + x) * 4 + channel];
    return sum / (kBlock * kBlock);
}

bool WriteFileBytes(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    if (!EnsureParentDir(path)) return false;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    std::fclose(f);
    return ok;
}


// Packet indices ffprobe flags as key frames, in stream order.
std::vector<size_t> KeyPackets(const std::wstring& file) {
    const ProcessResult r = RunProcess(Quote(FfprobePath()) +
                                       L" -v error -select_streams v:0 -show_entries packet=flags -of csv=p=0 " +
                                       Quote(file));
    REQUIRE(r.exit_code == 0);
    std::vector<size_t> keys;
    std::istringstream lines(r.out);
    std::string line;
    for (size_t i = 0; std::getline(lines, line); ++i)
        if (!line.empty() && line[0] == 'K') keys.push_back(i);
    return keys;
}

// Solid colours drawn into a BGRA texture on `adapter`, encoded by its backend, decoded by ffmpeg.
// The raw stream is written as-is (Annex-B .h264 or low-overhead .obu), so nothing of the muxer is
// under test: the encoder's colour, size, tags and key-frame flags against what ffprobe parses.
// `coded` is the size the stream is expected to decode at, when the encoder pads (AMF AV1 off its
// 64x16 grid); the encoder's sequence header must say the same.
void RoundTripColours(const EncodeAdapter& adapter, const std::wstring& out_name,
                      VideoCodec codec = VideoCodec::H264, uint32_t kWidth = 320, uint32_t kHeight = 180,
                      VideoSize coded = {}) {
    if (coded.width == 0) coded = {kWidth, kHeight};
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);
    device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);  // as Capture::Open does

    constexpr uint32_t kFps = 30, kFramesPerColour = 20;
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = kWidth;
    td.Height           = kHeight;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;  // what Capture's stage slots use
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));
    winrt::com_ptr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(device->CreateRenderTargetView(texture.get(), nullptr, rtv.put())));

    auto           encoder_ptr = CreateVideoEncoder(adapter.backend);
    IVideoEncoder& encoder     = *encoder_ptr;
    EncoderOptions opts;
    opts.codec = codec;
    REQUIRE_MESSAGE(encoder.TryOpen(device.get(), kWidth, kHeight, kFps, 4000, 1, opts), encoder.FaultReason());
    REQUIRE(encoder.Codec() == codec);
    REQUIRE_MESSAGE(encoder.RegisterSlot(texture.get(), kWidth, kHeight), encoder.FaultReason());
    MESSAGE("sequence params " << encoder.SequenceParams().size() << " bytes");
    if (codec == VideoCodec::AV1) {
        uint32_t w = 0, h = 0;
        REQUIRE(Av1CodedSize(encoder.SequenceParams().data(), encoder.SequenceParams().size(), w, h));
        CHECK(w == coded.width);
        CHECK(h == coded.height);
    }
    if (codec == VideoCodec::HEVC) {
        // One VPS, SPS and PPS and nothing else, and an hvcC made of them. The order varies (AMF
        // gives SPS, PPS, VPS); BuildHvcC sorts them.
        const auto& sp = encoder.SequenceParams();
        std::vector<int> types;
        for (size_t i = 0; i + 4 < sp.size(); ++i)
            if (sp[i] == 0 && sp[i + 1] == 0 && sp[i + 2] == 1) types.push_back((sp[i + 3] >> 1) & 0x3F);
        std::sort(types.begin(), types.end());
        CHECK(types == std::vector<int>{kHevcNalVps, kHevcNalSps, kHevcNalPps});
        CHECK_FALSE(BuildHvcC(sp).empty());
    }

    const Colour colours[] = {
        {"red", 255, 0, 0},      {"green", 0, 255, 0},     {"blue", 0, 0, 255},
        {"grey", 128, 128, 128}, {"white", 255, 255, 255}, {"near-black", 16, 16, 16},
        {"orange", 255, 128, 0},
    };

    std::vector<uint8_t> stream;
    std::vector<size_t>  keys;  // indices the encoder flagged is_keyframe
    uint64_t             timestamp = 0;
    for (const Colour& c : colours) {
        const float rgba[4] = {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, 1.0f};
        context->ClearRenderTargetView(rtv.get(), rgba);
        context->Flush();
        for (uint32_t i = 0; i < kFramesPerColour; ++i) {
            const bool first = timestamp == 0;
            const auto au    = encoder.EncodeSlot(0, kWidth, kHeight, timestamp++);
            REQUIRE_MESSAGE(au.ok, encoder.FaultReason());
            if (first) CHECK_MESSAGE(au.is_keyframe, "the first AU must be an IDR");
            if (au.is_keyframe) keys.push_back(static_cast<size_t>(timestamp - 1));
            stream.insert(stream.end(), au.data, au.data + au.size);
            encoder.UnlockLast();
        }
    }
    encoder.Close();

    const std::wstring file = TestOutputPath(L"gpu\\" + out_name);
    REQUIRE(WriteFileBytes(file, stream));

    const ProbeInfo probe = Probe(file);
    REQUIRE_MESSAGE(probe.ok, probe.error);
    const auto video = probe.Of("video");
    REQUIRE(video.size() == 1);
    CHECK(video[0].codec_name == VideoCodecName(codec));
    CHECK(video[0].width == coded.width);
    CHECK(video[0].height == coded.height);
    CHECK(video[0].color_range == "tv");
    CHECK(video[0].color_primaries == "bt709");
    CHECK(video[0].color_transfer == "bt709");
    CHECK(video[0].color_space == "bt709");
    CHECK(DecodeErrors(file).empty());
    // A one-second GOP: key frames every kFps frames, and the encoder's flag on exactly those.
    std::vector<size_t> expected_keys;
    for (size_t i = 0; i < std::size(colours) * kFramesPerColour; i += kFps) expected_keys.push_back(i);
    CHECK(keys == expected_keys);
    CHECK(KeyPackets(file) == expected_keys);

    const VideoBgra decoded = DecodeVideoBgra(file);
    REQUIRE(decoded.FrameCount() == std::size(colours) * kFramesPerColour);
    constexpr double kTolerance = 5.0;  // 8-bit YUV rounding on a near-lossless flat frame
    for (size_t i = 0; i < std::size(colours); ++i) {
        const Colour& c     = colours[i];
        const size_t  frame = (i + 1) * kFramesPerColour - 1;  // rate control has settled by now
        const double  r     = CentreMean(decoded, frame, 2);
        const double  g     = CentreMean(decoded, frame, 1);
        const double  b     = CentreMean(decoded, frame, 0);
        CAPTURE(c.name);
        MESSAGE(std::string(c.name) << ": sent " << int(c.r) << "," << int(c.g) << "," << int(c.b) << "  decoded "
                       << r << "," << g << "," << b);
        CHECK(std::abs(r - c.r) <= kTolerance);
        CHECK(std::abs(g - c.g) <= kTolerance);
        CHECK(std::abs(b - c.b) <= kTolerance);
    }
    if (coded.height > kHeight) {
        // What the padding decodes as, for the Codec card's note. Last frame, last colour.
        const size_t   last = decoded.FrameCount() - 1;
        const uint8_t* px   = decoded.Frame(last) + size_t(coded.height - 1) * decoded.width * 4 + size_t(kWidth / 2) * 4;
        MESSAGE("padding row " << coded.height - 1 << " decodes as " << int(px[2]) << "," << int(px[1]) << ","
                               << int(px[0]) << " (the picture is " << std::string(colours[std::size(colours) - 1].name) << ")");
    }
}

}  // namespace

TEST_CASE("gpu: NVENC round-trips solid colours and tags the stream BT.709 limited" *
          doctest::test_suite("gpu")) {
    RoundTripColours(NvidiaAdapter(), L"colours.h264");
}

TEST_CASE("gpu: AMF round-trips solid colours and tags the stream BT.709 limited" *
          doctest::test_suite("gpu")) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    RoundTripColours(*amd, L"colours-amf.h264");
}

TEST_CASE("gpu: NVENC HEVC round-trips solid colours, tags BT.709 limited, flags key frames" *
          doctest::test_suite("gpu")) {
    RoundTripColours(NvidiaAdapter(), L"colours.hevc", VideoCodec::HEVC);
}

TEST_CASE("gpu: NVENC HEVC through API 11.1 round-trips solid colours" * doctest::test_suite("gpu")) {
    NvencApiCapForTest cap(kNvencApi11_1);
    RoundTripColours(NvidiaAdapter(), L"colours-api11.hevc", VideoCodec::HEVC);
}

TEST_CASE("gpu: AMF HEVC round-trips solid colours, tags BT.709 limited, flags key frames" *
          doctest::test_suite("gpu")) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    RoundTripColours(*amd, L"colours-amf.hevc", VideoCodec::HEVC);
    // 1080 is off HEVC's 64-line CTB grid: the SPS conformance window must crop it back.
    RoundTripColours(*amd, L"colours-amf-1080p.hevc", VideoCodec::HEVC, 1920, 1080);
}

TEST_CASE("gpu: NVENC AV1 round-trips solid colours, tags BT.709 limited, flags key frames" *
          doctest::test_suite("gpu")) {
    if (!NvencRecordsAv1()) {
        MESSAGE("this NVIDIA GPU has no AV1 encoder: skipped");
        return;
    }
    RoundTripColours(NvidiaAdapter(), L"colours.obu", VideoCodec::AV1);
}

TEST_CASE("gpu: AMF AV1 round-trips solid colours, tags BT.709 limited, flags key frames" *
          doctest::test_suite("gpu")) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    // 320x176: on RDNA3's 64x16 grid, so it codes exactly.
    RoundTripColours(*amd, L"colours-amf.obu", VideoCodec::AV1, 320, 176);
}

// Off that grid it pads whatever AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE says (1080 lines code as
// 1082). encode.amf_av1_unaligned=pad relies on the sequence header naming the padded size, which
// the mux writes. Expected sizes are PredictPaddedSize's, so a driver that pads differently fails here.
TEST_CASE("gpu: AMF AV1 off its alignment grid pads, and the sequence header says to what" *
          doctest::test_suite("gpu")) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    uint32_t aw = 1, ah = 1;
    REQUIRE(AmfAv1AlignmentInProcess(*amd, aw, ah));
    MESSAGE("AV1 alignment " << aw << "x" << ah);
    RoundTripColours(*amd, L"colours-amf-1080p.obu", VideoCodec::AV1, 1920, 1080,
                     PredictPaddedSize({1920, 1080}, aw, ah, Av1PadRule::kAmf));
    RoundTripColours(*amd, L"colours-amf-180.obu", VideoCodec::AV1, 320, 180,
                     PredictPaddedSize({320, 180}, aw, ah, Av1PadRule::kAmf));
}

TEST_CASE("gpu: Quick Sync round-trips solid colours in every codec it has, tags BT.709 limited, flags key frames" *
          doctest::test_suite("gpu")) {
    for (const VideoCodec codec : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        const std::string name = VideoCodecName(codec);
        CAPTURE(name);
        const auto intel = IntelAdapter(codec);
        if (!intel) {
            MESSAGE("no Intel adapter with " << name << ": skipped");
            continue;
        }
        const std::wstring ext = codec == VideoCodec::AV1 ? L".obu" : codec == VideoCodec::HEVC ? L".hevc" : L".h264";
        // 180 and 1080 lines are off the 16-line grid the encoder's frames sit on: the stream must
        // crop the padding away.
        RoundTripColours(*intel, L"colours-qsv" + ext, codec);
        RoundTripColours(*intel, L"colours-qsv-1080p" + ext, codec, 1920, 1080);
    }
}

// Every rate control and preset the settings offer, at a GOP and bitrate past the API's 16-bit fields.
TEST_CASE("gpu: Quick Sync gives one frame out for one frame in with every preset and rate control" *
          doctest::test_suite("gpu")) {
    const auto intel = IntelAdapter();
    if (!intel) {
        MESSAGE("no Intel adapter: skipped");
        return;
    }
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(intel->luid, device, context, error), error);
    D3D11_TEXTURE2D_DESC td{1280, 720, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    winrt::com_ptr<ID3D11Texture2D>        texture;
    winrt::com_ptr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));
    REQUIRE(SUCCEEDED(device->CreateRenderTargetView(texture.get(), nullptr, rtv.put())));
    for (const VideoCodec codec : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        for (const char* rate_control : {"vbr", "cbr", "cqp"}) {
            for (const char* preset : {"p1", "p4", "p7"}) {
                const std::string label = std::string(VideoCodecName(codec)) + " " + rate_control + " " + preset;
                CAPTURE(label);
                EncoderOptions opts;
                opts.codec        = codec;
                opts.rate_control = rate_control;
                opts.preset       = preset;
                auto encoder      = CreateVideoEncoder(intel->backend);
                REQUIRE_MESSAGE(encoder->TryOpen(device.get(), 1280, 720, 24, 100000, 1, opts), encoder->FaultReason());
                if (encoder->Codec() != codec) break;
                REQUIRE(encoder->RegisterSlot(texture.get(), 1280, 720));
                std::vector<uint64_t> keys;
                for (uint64_t i = 0; i < 50; ++i) {
                    const float shade  = static_cast<float>(i % 10) / 10.0f;
                    const float rgba[] = {shade, 1.0f - shade, 0.5f, 1.0f};
                    context->ClearRenderTargetView(rtv.get(), rgba);
                    const auto au = encoder->EncodeSlot(0, 1280, 720, i);
                    REQUIRE_MESSAGE(au.ok, encoder->FaultReason());
                    REQUIRE(au.size > 0);
                    if (au.is_keyframe) keys.push_back(i);
                    encoder->UnlockLast();
                }
                CHECK(keys == std::vector<uint64_t>{0, 24, 48});
                encoder->Close();
            }
        }
    }
}

// The fallback path, forced: a GPU "without" AV1 opens H.264 and says so.
TEST_CASE("gpu: an encoder asked for AV1 on a GPU without it opens H.264" * doctest::test_suite("gpu")) {
    SetAv1UnsupportedForTest(true);
    const EncodeAdapter adapter = NvidiaAdapter();
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);
    auto encoder = CreateVideoEncoder(adapter.backend);
    EncoderOptions opts;
    opts.codec = VideoCodec::AV1;
    REQUIRE_MESSAGE(encoder->TryOpen(device.get(), 320, 180, 30, 4000, 1, opts), encoder->FaultReason());
    CHECK(encoder->Codec() == VideoCodec::H264);
    CHECK(!encoder->SequenceParams().empty());
    CHECK(encoder->SequenceParams()[0] == 0);  // Annex-B start code, not an OBU
    encoder->Close();
    if (const auto amd = AmdAdapter()) {
        winrt::com_ptr<ID3D11Device>        amd_device;
        winrt::com_ptr<ID3D11DeviceContext> amd_context;
        REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(amd->luid, amd_device, amd_context, error), error);
        auto amf = CreateVideoEncoder(amd->backend);
        REQUIRE_MESSAGE(amf->TryOpen(amd_device.get(), 320, 180, 30, 4000, 1, opts), amf->FaultReason());
        CHECK(amf->Codec() == VideoCodec::H264);
        amf->Close();
    }
    SetAv1UnsupportedForTest(false);
}

// A minimized window's 160x28 and a size past H.264's maximum: each hardware encoder either opens,
// or refuses with kFaultSizeOutOfRange and its range, and opens at the size FitIntoLimits makes of it.
void RefusesSizesOutsideItsCaps(const std::vector<EncodeAdapter>& adapters) {
    for (const EncodeAdapter& adapter : adapters) {
        winrt::com_ptr<ID3D11Device>        device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        std::string                         error;
        REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);
        for (const VideoCodec codec : {VideoCodec::H264, VideoCodec::AV1}) {
            for (const VideoSize size : {VideoSize{160, 28}, VideoSize{8192, 2304}}) {
                const std::string label = std::string(BackendName(adapter.backend)) + " " + VideoCodecName(codec);
                CAPTURE(label);
                CAPTURE(size.width);
                EncoderOptions opts;
                opts.codec   = codec;
                auto encoder = CreateVideoEncoder(adapter.backend);
                if (encoder->TryOpen(device.get(), size.width, size.height, 30, 4000, 1, opts)) {
                    MESSAGE("opened as is");
                    encoder->Close();
                    continue;
                }
                REQUIRE_MESSAGE(encoder->FaultCode() == IVideoEncoder::kFaultSizeOutOfRange, encoder->FaultReason());
                const auto lim = encoder->SizeLimits();
                REQUIRE(lim);
                MESSAGE("range ", lim->min_width, "x", lim->min_height, " to ", lim->max_width, "x", lim->max_height);
                const VideoSize fit = FitIntoLimits(size, lim->min_width, lim->min_height, lim->max_width, lim->max_height);
                encoder->Close();
                encoder = CreateVideoEncoder(adapter.backend);
                CHECK_MESSAGE(encoder->TryOpen(device.get(), fit.width, fit.height, 30, 4000, 1, opts), encoder->FaultReason());
                encoder->Close();
            }
        }
    }
}

TEST_CASE("gpu: a hardware encoder refuses a size outside its caps with its range, and opens fitted" *
          doctest::test_suite("gpu")) {
    std::vector<EncodeAdapter> adapters{NvidiaAdapter()};
    if (const auto amd = AmdAdapter()) adapters.push_back(*amd);
    RefusesSizesOutsideItsCaps(adapters);
}

TEST_CASE("gpu: Quick Sync refuses a size outside its caps with its range, and opens fitted" *
          doctest::test_suite("gpu")) {
    const auto intel = IntelAdapter();
    if (!intel) {
        MESSAGE("no Intel adapter: skipped");
        return;
    }
    RefusesSizesOutsideItsCaps({*intel});
}

// A driver from 471.41 to 569 stops at API 11.x: the 11.1 copy records H.264 with the same colours.
TEST_CASE("gpu: NVENC through API 11.1 round-trips solid colours and tags the stream BT.709 limited" *
          doctest::test_suite("gpu")) {
    NvencApiCapForTest cap(kNvencApi11_1);
    RoundTripColours(NvidiaAdapter(), L"colours-api11.h264");
}

TEST_CASE("gpu: NVENC through API 11.1 opens H.264 when asked for AV1, and the probe says why" *
          doctest::test_suite("gpu")) {
    const EncodeAdapter adapter = NvidiaAdapter();
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);

    const NvencSessionProbe full = ProbeNvencSession(device.get());
    REQUIRE_MESSAGE(full.session_ok, full.fail_reason);
    CHECK(full.driver_max_api >= kNvencApi13_0);

    NvencApiCapForTest cap(kNvencApi11_1);
    const NvencSessionProbe p = ProbeNvencSession(device.get());
    REQUIRE_MESSAGE(p.session_ok, p.fail_reason);
    CHECK(p.driver_max_api == kNvencApi11_1);
    CHECK(p.h264);
    CHECK(p.hevc == full.hevc);
    CHECK_FALSE(p.av1);
    CHECK_FALSE(p.driver_too_old);
    // Whether the GPU's AV1 shows through an 11.1 session is the driver's call; with it, the UI
    // names the driver instead of the GPU.
    MESSAGE("AV1 GUID listed through 11.1: " << p.av1_needs_newer_driver << " (full API av1=" << full.av1 << ")");
    if (!full.av1) CHECK_FALSE(p.av1_needs_newer_driver);

    auto           encoder = CreateVideoEncoder(adapter.backend);
    EncoderOptions opts;
    opts.codec = VideoCodec::AV1;
    REQUIRE_MESSAGE(encoder->TryOpen(device.get(), 320, 180, 30, 4000, 1, opts), encoder->FaultReason());
    CHECK(encoder->Codec() == VideoCodec::H264);
    REQUIRE(!encoder->SequenceParams().empty());
    CHECK(encoder->SequenceParams()[0] == 0);  // Annex-B start code, not an OBU
    encoder->Close();
}

// Below 11.1 no copy fits: the probe and the encoder both name the driver, without trying a session.
TEST_CASE("gpu: NVENC below API 11.1 reports the driver too old" * doctest::test_suite("gpu")) {
    const EncodeAdapter adapter = NvidiaAdapter();
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);

    NvencApiCapForTest cap(0xB0);
    const NvencSessionProbe p = ProbeNvencSession(device.get());
    CHECK_FALSE(p.session_ok);
    CHECK(p.driver_too_old);
    CHECK(p.fail_reason == IVideoEncoder::kFaultDriverTooOld);

    auto encoder = CreateVideoEncoder(adapter.backend);
    CHECK_FALSE(encoder->TryOpen(device.get(), 320, 180, 30, 4000, 1, {}));
    CHECK(encoder->FaultCode() == IVideoEncoder::kFaultDriverTooOld);
}


// Settings offers all seven. H.264's p6 and p7 turn lookahead on in their own config, so every
// frame faulted with NV_ENC_ERR_NEED_MORE_INPUT (found 2026-11-03).
TEST_CASE("gpu: every NVENC preset gives one frame out for one frame in" * doctest::test_suite("gpu")) {
    const EncodeAdapter adapter = NvidiaAdapter();
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);
    device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    constexpr uint32_t kW = 320, kH = 180;
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = kW;
    td.Height           = kH;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));

    for (const VideoCodec codec : {VideoCodec::H264, VideoCodec::AV1}) {
        for (const char* preset : {"p1", "p2", "p3", "p4", "p5", "p6", "p7"}) {
            INFO(VideoCodecName(codec), " ", preset);
            auto encoder = CreateVideoEncoder(adapter.backend);
            EncoderOptions opts;
            opts.codec  = codec;
            opts.preset = preset;
            REQUIRE_MESSAGE(encoder->TryOpen(device.get(), kW, kH, 30, 2000, 1, opts), encoder->FaultReason());
            REQUIRE_MESSAGE(encoder->RegisterSlot(texture.get(), kW, kH), encoder->FaultReason());
            for (uint64_t t = 0; t < 5; ++t) {
                const auto au = encoder->EncodeSlot(0, kW, kH, t);
                REQUIRE_MESSAGE(au.ok, encoder->FaultReason());
                CHECK(au.size > 0);
                encoder->UnlockLast();
            }
            encoder->Close();
        }
    }
}

// A live preset change keeps the stream headers and the GOP, and carries Open's overrides: p7 with
// H.264's own lookahead back on would fault every frame with NEED_MORE_INPUT. HEVC's presets differ
// in reference count, so its change is undone and waits for the next Open.
namespace {
// The parameter sets in an Annex-B buffer (H.264 SPS/PPS, HEVC VPS/SPS/PPS), sorted: AMF's HEVC
// ExtraData and its key frames carry the same three in different orders.
std::vector<std::vector<uint8_t>> ParameterSets(const uint8_t* p, size_t n, VideoCodec codec) {
    std::vector<size_t> starts;  // first byte after each start code
    for (size_t i = 0; i + 3 <= n; ++i)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) starts.push_back(i + 3);
    std::vector<std::vector<uint8_t>> sets;
    for (size_t k = 0; k < starts.size(); ++k) {
        size_t end = k + 1 < starts.size() ? starts[k + 1] - 3 : n;
        while (end > starts[k] && p[end - 1] == 0) --end;  // a 4-byte start code's leading zero
        if (end == starts[k]) continue;
        const uint8_t head = p[starts[k]];
        const int     type = codec == VideoCodec::HEVC ? (head >> 1) & 0x3F : head & 0x1F;
        const bool    param = codec == VideoCodec::HEVC ? type >= 32 && type <= 34 : type == 7 || type == 8;
        if (param) sets.emplace_back(p + starts[k], p + end);
    }
    std::sort(sets.begin(), sets.end());
    return sets;
}

// A key frame's in-band headers are what SequenceParams() hands the mux for avcC/hvcC/av1C: AMF's
// right after Init once lacked the H.264 VUI and part of the AV1 sequence header.
void CheckInBandHeaders(VideoCodec codec, const IVideoEncoder::AccessUnit& au, const std::vector<uint8_t>& params) {
    REQUIRE(!params.empty());
    if (codec == VideoCodec::AV1) {
        CHECK(std::search(au.data, au.data + au.size, params.begin(), params.end()) != au.data + au.size);
        return;
    }
    const auto in_band = ParameterSets(au.data, au.size, codec);
    CHECK(!in_band.empty());
    CHECK(in_band == ParameterSets(params.data(), params.size(), codec));
}

// Opens each codec at p4, encodes, then switches to p7 and p1 between frames: `want(codec)` is the
// result each switch must give, and the stream keeps its headers with no key frame until the GOP's
// second one (1 s), whose in-band headers still match SequenceParams(), as the first's do.
// p7 and p1 land on different presets for every backend (AMF maps p1..p7 onto three).
void LivePresetChanges(const EncodeAdapter& adapter,
                       IVideoEncoder::PresetChange (*want)(VideoCodec)) {
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);
    device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    constexpr uint32_t kW = 320, kH = 180;
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = kW;
    td.Height           = kH;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));

    for (const VideoCodec codec : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        INFO(VideoCodecName(codec));
        auto encoder = CreateVideoEncoder(adapter.backend);
        EncoderOptions opts;
        opts.codec  = codec;
        opts.preset = "p4";
        constexpr uint32_t kFps = 30;  // a key frame every second: t = 0 and t = 30
        REQUIRE_MESSAGE(encoder->TryOpen(device.get(), kW, kH, kFps, 2000, 1, opts), encoder->FaultReason());
        REQUIRE_MESSAGE(encoder->RegisterSlot(texture.get(), kW, kH), encoder->FaultReason());
        const std::vector<uint8_t> headers = encoder->SequenceParams();
        const auto encode = [&](uint64_t from, uint64_t to) {
            for (uint64_t t = from; t < to; ++t) {
                const auto au = encoder->EncodeSlot(0, kW, kH, t);
                REQUIRE_MESSAGE(au.ok, encoder->FaultReason());
                CHECK(au.size > 0);
                CHECK(au.is_keyframe == (t % kFps == 0));
                if (au.is_keyframe) {
                    INFO("key frame at " << t);
                    CheckInBandHeaders(encoder->Codec(), au, headers);
                }
                encoder->UnlockLast();
            }
        };
        encode(0, 4);
        uint64_t next = 4;
        for (const char* preset : {"p7", "p1"}) {
            INFO(preset);
            CHECK(encoder->SetPreset(preset) == want(codec));
            CHECK_FALSE(encoder->Faulted());
            CHECK(encoder->SequenceParams() == headers);
            encode(next, next + 4);
            next += 4;
        }
        encode(next, kFps + 1);
        encoder->Close();
    }
}
}  // namespace

TEST_CASE("gpu: NVENC changes preset live without new headers or a key frame" * doctest::test_suite("gpu")) {
    // HEVC's presets differ in reference count, so NVENC refuses that change (nvenc_impl.inl).
    LivePresetChanges(NvidiaAdapter(), [](VideoCodec codec) {
        return codec == VideoCodec::HEVC ? IVideoEncoder::PresetChange::kUnsupported
                                         : IVideoEncoder::PresetChange::kApplied;
    });
}

TEST_CASE("gpu: AMF changes preset live in every codec without a key frame" * doctest::test_suite("gpu")) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    LivePresetChanges(*amd, [](VideoCodec) { return IVideoEncoder::PresetChange::kApplied; });
}

TEST_CASE("x264 on WARP round-trips solid colours, tags BT.709 limited, flags key frames") {
    RoundTripColours(WarpCpuAdapter(), L"x264_colours.h264");
}

TEST_CASE("x264 asked for AV1 opens H.264, with SPS and PPS only in its sequence params") {
    const EncodeAdapter adapter = WarpCpuAdapter();
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(adapter.luid, device, context, error), error);
    auto encoder = CreateVideoEncoder(adapter.backend);
    EncoderOptions opts;
    opts.codec = VideoCodec::AV1;
    REQUIRE_MESSAGE(encoder->TryOpen(device.get(), 320, 180, 30, 4000, 1, opts), encoder->FaultReason());
    CHECK(encoder->Codec() == VideoCodec::H264);
    // Two start-code-prefixed NALs, SPS (7) then PPS (8): x264's version SEI must not reach avcC.
    const auto& sp = encoder->SequenceParams();
    std::vector<uint8_t> types;
    for (size_t i = 0; i + 4 < sp.size(); ++i)
        if (sp[i] == 0 && sp[i + 1] == 0 && sp[i + 2] == 1) types.push_back(sp[i + 3] & 0x1F);
    CHECK(types == std::vector<uint8_t>{7, 8});
    // An odd size is refused (4:2:0), not silently cropped: ResolveOutputSize hands out even sizes.
    auto odd = CreateVideoEncoder(adapter.backend);
    CHECK_FALSE(odd->TryOpen(device.get(), 321, 180, 30, 4000, 1, {}));
}

// What CPU mode costs per tick, on the real capture GPU: 1080p with a busy, moving picture (a fresh
// noise-and-gradient frame uploaded before every encode, outside the timing), each preset at 60 fps.
// Prints p50/p99 of EncodeSlot, which is what the pacer waits on: NV12 passes, readback and x264.
TEST_CASE("gpu: x264 per-frame latency at 1080p" * doctest::test_suite("gpu")) {
    auto picked = ResolveEncodeAdapter("cpu", MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
    REQUIRE(picked);
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(picked->luid, device, context, error), error);
    device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    MESSAGE("capture adapter: " << NarrowUtf8(picked->description));

    constexpr uint32_t kW = 1920, kH = 1080, kFrames = 300;
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = kW;
    td.Height           = kH;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));

    // A gradient that scrolls, plus blocks of hash noise that move: motion everywhere, some of it
    // compressible, roughly like game footage and unlike a flat test card.
    std::vector<uint32_t> pixels(size_t(kW) * kH);
    auto draw = [&](uint32_t f) {
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t h = (x / 8 + f) * 2654435761u ^ (y / 8) * 40503u;
                h ^= h >> 13;
                const uint8_t n = ((x / 64 + y / 64 + f / 4) % 3 == 0) ? uint8_t(h) : 0;
                const uint8_t r = uint8_t((x + f * 4) & 0xFF) ^ n, g = uint8_t((y + f * 2) & 0xFF), b = uint8_t((x + y) / 16) ^ n;
                pixels[size_t(y) * kW + x] = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
            }
        context->UpdateSubresource(texture.get(), 0, nullptr, pixels.data(), kW * 4, 0);
    };

    for (const char* preset : {"p1", "p5"}) {
        auto           encoder = CreateVideoEncoder(EncoderBackend::X264);
        EncoderOptions opts;
        opts.preset = preset;
        REQUIRE_MESSAGE(encoder->TryOpen(device.get(), kW, kH, 60, 20000, 2, opts), encoder->FaultReason());
        REQUIRE(encoder->RegisterSlot(texture.get(), kW, kH));
        // CPU time spent encoding: the whole process minus this thread's own drawing.
        auto cpu_s = [](HANDLE h, bool thread) {
            FILETIME c, e, k, u;
            (thread ? GetThreadTimes(h, &c, &e, &k, &u) : GetProcessTimes(h, &c, &e, &k, &u));
            auto v = [](FILETIME t) { return double((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 1e7; };
            return v(k) + v(u);
        };
        double              draw_cpu = 0;
        const double        proc0    = cpu_s(GetCurrentProcess(), false);
        std::vector<double> ms;
        for (uint32_t f = 0; f < kFrames; ++f) {
            const double d0 = cpu_s(GetCurrentThread(), true);
            draw(f);
            draw_cpu += cpu_s(GetCurrentThread(), true) - d0;
            context->Flush();
            const int64_t t0 = QpcNow();
            const auto    au = encoder->EncodeSlot(0, kW, kH, f);
            ms.push_back(double(QpcNow() - t0) * 1000.0 / double(QpcFrequency()));
            REQUIRE_MESSAGE(au.ok, encoder->FaultReason());
            encoder->UnlockLast();
        }
        const double encode_cpu = cpu_s(GetCurrentProcess(), false) - proc0 - draw_cpu;
        encoder->Close();
        std::sort(ms.begin(), ms.end());
        const double p50 = ms[ms.size() / 2], p99 = ms[ms.size() * 99 / 100];
        MESSAGE("x264 " << std::string(X264PresetFor(preset)) << " 1080p60: p50 " << p50 << " ms, p99 " << p99
                        << " ms, max " << ms.back() << " ms, " << encode_cpu / (kFrames / 60.0)
                        << " cores at 60 fps");
        CHECK(p50 < 16.6);
    }
}

// Capture's frame copies (WGC pool thread) and NVENC's input mapping (pacer thread) share one
// immediate context, and only Capture's own calls take its mutex, so the device has to be
// multithread-protected. The WinRT wrapper WGC needs does not do it (checked here first, since
// that's the assumption that was wrong); Capture::Open must. Opens a WGC session on the primary
// monitor without starting it: nothing is drawn and no border appears.
TEST_CASE("gpu: Capture's device is multithread-protected for NVENC on another thread" *
          doctest::test_suite("gpu")) {
    {
        winrt::com_ptr<ID3D11Device>        device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        std::string                         error;
        REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(NvidiaAdapter().luid, device, context, error), error);
        const auto dxgi = device.as<IDXGIDevice>();
        winrt::com_ptr<IInspectable> winrt_device;
        REQUIRE(SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), winrt_device.put())));
        MESSAGE("WinRT wrapper alone turns protection on: "
                << device.as<ID3D11Multithread>()->GetMultithreadProtected());
    }

    Capture capture;
    REQUIRE(capture.Open(/*capture_cursor=*/false, CaptureTarget{}, NvidiaAdapter().luid));
    winrt::com_ptr<ID3D11Device> device;
    device.copy_from(capture.Device());
    CHECK(device.as<ID3D11Multithread>()->GetMultithreadProtected() == TRUE);
    capture.Close();
}

// A measurement, not a pass/fail check: AMF at 1080p30 on the AMD GPU while other devices on it
// copy 256 MB textures back to back. Reports how many frames needed more than one QueryOutput wait
// and how long. Opt-in (OMBRA_TEST_AMF_LOAD=N, N load threads): it saturates the GPU that drives the display.
TEST_CASE("gpu: AMF under a saturated GPU waits for late frames instead of faulting" *
          doctest::test_suite("gpu")) {
    char flag[8]{};
    if (!GetEnvironmentVariableA("OMBRA_TEST_AMF_LOAD", flag, sizeof flag)) {
        MESSAGE("OMBRA_TEST_AMF_LOAD unset: skipped");
        return;
    }
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }

    // Wall-clock cap. At kLoadCapS the load stops (does a stuck encode come back once the GPU is
    // free?); at kHardCapS the process exits, naming the phase it was stuck in.
    constexpr int64_t        kLoadCapS = 60, kHardCapS = 90;
    const int64_t            started = QpcNow();
    auto                     elapsed_ms = [&] { return (QpcNow() - started) * 1000 / QpcFrequency(); };
    std::atomic<const char*> phase{"load start"};
    std::atomic<uint32_t>    at_frame{0};
    std::atomic<bool>        done{false};
    auto                     trace = [&](const char* p) {
        phase = p;
        fprintf(stderr, "[amf load %6lld ms] %s\n", static_cast<long long>(elapsed_ms()), p);
        fflush(stderr);
    };

    std::atomic<bool>        stop{false};
    std::atomic<uint64_t>    copies{0};
    const int                threads = (std::min)(16, (std::max)(1, atoi(flag)));
    // Per load thread: 0 starting, 1 copying, 2 waiting for the GPU, 3 tearing down, 4 exited, 5 failed setup.
    std::atomic<int>         state[16]{};
    std::atomic<uint64_t>    batches[16]{};
    std::thread              cap([&] {
        bool load_stopped = false;
        while (!done.load()) {
            Sleep(250);
            const int64_t s = elapsed_ms() / 1000;
            if (!load_stopped && s >= kLoadCapS) {
                load_stopped = true;
                fprintf(stderr, "[amf load] %llds cap: stopping load (phase %s, frame %u)\n",
                        static_cast<long long>(kLoadCapS), phase.load(), at_frame.load());
                fflush(stderr);
                stop = true;
            }
            if (s >= kHardCapS) {
                fprintf(stderr, "[amf load] %llds hard cap: stuck in %s at frame %u, %llu copies; exiting\n",
                        static_cast<long long>(kHardCapS), phase.load(), at_frame.load(),
                        static_cast<unsigned long long>(copies.load()));
                for (int t = 0; t < threads; ++t)
                    fprintf(stderr, "[amf load]   thread %d: state %d, %llu batches\n", t, state[t].load(),
                            static_cast<unsigned long long>(batches[t].load()));
                fflush(stderr);
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }
    });
    std::vector<std::thread> load;
    for (int t = 0; t < threads; ++t) {
        load.emplace_back([&, t, luid = amd->luid] {
            struct Exit {
                std::atomic<int>& s;
                ~Exit() {
                    if (s.load() != 5) s = 4;
                }
            } on_exit{state[t]};
            winrt::com_ptr<ID3D11Device>        dev;
            winrt::com_ptr<ID3D11DeviceContext> ctx;
            std::string                         err;
            if (!CreateD3D11DeviceOnAdapter(luid, dev, ctx, err)) {
                state[t] = 5;
                return;
            }
            D3D11_TEXTURE2D_DESC d{};
            d.Width = d.Height = 8192;
            d.MipLevels = d.ArraySize = 1;
            d.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage            = D3D11_USAGE_DEFAULT;
            d.BindFlags        = D3D11_BIND_RENDER_TARGET;
            winrt::com_ptr<ID3D11Texture2D> a, b;
            if (FAILED(dev->CreateTexture2D(&d, nullptr, a.put())) || FAILED(dev->CreateTexture2D(&d, nullptr, b.put())))
            {
                state[t] = 5;
                return;
            }
            // Keep at most two batches queued. Unbounded, the runtime accepts minutes of copies up
            // front and teardown waits for all of them.
            D3D11_QUERY_DESC                qd{D3D11_QUERY_EVENT, 0};
            winrt::com_ptr<ID3D11Query>     fence[2];
            if (FAILED(dev->CreateQuery(&qd, fence[0].put())) || FAILED(dev->CreateQuery(&qd, fence[1].put()))) {
                state[t] = 5;
                return;
            }
            for (uint64_t n = 0; !stop.load(); ++n) {
                ID3D11Query* f = fence[n % 2].get();
                state[t] = 2;
                if (n >= 2) {
                    BOOL signalled = FALSE;
                    while (ctx->GetData(f, &signalled, sizeof signalled, 0) == S_FALSE && !stop.load()) Sleep(1);
                }
                state[t] = 1;
                for (int i = 0; i < 8; ++i) {
                    ctx->CopyResource(b.get(), a.get());
                    ctx->CopyResource(a.get(), b.get());
                }
                ctx->End(f);
                ctx->Flush();
                copies += 16;
                ++batches[t];
            }
            state[t] = 3;
        });
    }

    constexpr uint32_t kW = 1920, kH = 1080, kFps = 30, kFrames = 300;
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(amd->luid, device, context, error), error);
    device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW;
    td.Height = kH;
    td.MipLevels = td.ArraySize = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));
    winrt::com_ptr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(device->CreateRenderTargetView(texture.get(), nullptr, rtv.put())));

    trace("encoder create");
    auto           encoder = CreateVideoEncoder(EncoderBackend::Amf);
    EncoderOptions opts;
    opts.codec = VideoCodec::H264;
    trace("TryOpen");
    const bool opened = encoder->TryOpen(device.get(), kW, kH, kFps, 12000, 2, opts);
    trace("RegisterSlot");
    const bool registered = opened && encoder->RegisterSlot(texture.get(), kW, kH);

    std::vector<double> ms;
    uint32_t            encoded = 0;
    bool                capped  = false;
    trace("encode loop");
    for (uint32_t i = 0; registered && i < kFrames; ++i) {
        if (stop.load()) {
            capped = true;
            break;
        }
        at_frame = i;
        const float c[4] = {float(i % 30) / 30.f, 0.5f, float(i % 7) / 7.f, 1.f};
        context->ClearRenderTargetView(rtv.get(), c);
        const int64_t t0 = QpcNow();
        const auto    au = encoder->EncodeSlot(0, kW, kH, i);
        ms.push_back(double(QpcNow() - t0) * 1000.0 / double(QpcFrequency()));
        if (ms.back() > 100.0)
            fprintf(stderr, "[amf load %6lld ms] frame %u took %.0f ms\n", static_cast<long long>(elapsed_ms()), i,
                    ms.back());
        if (!au.ok) break;
        ++encoded;
        encoder->UnlockLast();
        if (i % 30 == 0) {
            fprintf(stderr, "[amf load %6lld ms] frame %u, %llu copies, batches/state",
                    static_cast<long long>(elapsed_ms()), i, static_cast<unsigned long long>(copies.load()));
            for (int t = 0; t < threads; ++t)
                fprintf(stderr, " %llu/%d", static_cast<unsigned long long>(batches[t].load()), state[t].load());
            fprintf(stderr, "\n");
            fflush(stderr);
        }
        Sleep(1000 / kFps);
    }
    trace("stopping load");
    stop = true;
    for (auto& t : load) t.join();
    trace("done");
    done = true;
    cap.join();
    REQUIRE_MESSAGE(opened, encoder->FaultReason());
    REQUIRE(registered);
    if (capped) MESSAGE("load cap hit at frame " << encoded);

    std::vector<double> sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&](double p) { return sorted.empty() ? 0.0 : sorted[size_t(p * double(sorted.size() - 1))]; };
    MESSAGE("AMF under load: " << encoded << "/" << kFrames << " frames, " << copies.load()
                                << " 256 MB copies; encode p50 " << pct(0.5) << " ms, p99 " << pct(0.99)
                                << ", max " << pct(1.0) << "; late " << encoder->LateFrames() << ", longest wait "
                                << encoder->LongestWaitMs() << " ms; fault: "
                                << (encoder->Faulted() ? encoder->FaultReason() : std::string("none")));
    CHECK(encoded == kFrames);
}

namespace {
struct ProcessUsage {
    double private_mb = 0, gpu_mb = 0;  // gpu: this process's local + non-local on every adapter
    DWORD  threads = 0, handles = 0;
};

ProcessUsage SampleProcessUsage() {
    ProcessUsage u;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    u.private_mb = pmc.PrivateUsage / 1048576.0;
    winrt::com_ptr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
        winrt::com_ptr<IDXGIAdapter1> a;
        for (UINT i = 0; factory->EnumAdapters1(i, a.put()) != DXGI_ERROR_NOT_FOUND; ++i, a = nullptr) {
            const auto a3 = a.try_as<IDXGIAdapter3>();
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (!a3) continue;
            if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
                u.gpu_mb += info.CurrentUsage / 1048576.0;
            if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info)))
                u.gpu_mb += info.CurrentUsage / 1048576.0;
        }
    }
    GetProcessHandleCount(GetCurrentProcess(), &u.handles);
    if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
            u.threads += te.th32OwnerProcessID == GetCurrentProcessId();
        CloseHandle(snap);
    }
    return u;
}
}  // namespace

// A stuck encode leaves a frame in flight, and Terminate on a stuck engine has crashed in AMD's
// driver: Close waits for the frame (bounded), then leaks the encoder instead. The frame here is
// counted, never submitted, so it can't come back. Also reports what one leaked 1080p session
// costs, with its D3D11 device and texture, as a pipeline generation would leave it.
TEST_CASE("gpu: AMF Close leaks an encoder whose frame never comes back, after a bounded wait" *
          doctest::test_suite("gpu")) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    constexpr uint32_t kW = 1920, kH = 1080, kFps = 60;
    // One pipeline generation: device, stage texture, encoder, a few frames, Close. Returns Close's ms.
    auto generation = [&](bool lose_frame) {
        winrt::com_ptr<ID3D11Device>        device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        std::string                         error;
        REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(amd->luid, device, context, error), error);
        device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kW;
        td.Height = kH;
        td.MipLevels = td.ArraySize = 1;
        td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        winrt::com_ptr<ID3D11Texture2D> texture;
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, texture.put())));
        AmfEncoder encoder;
        REQUIRE_MESSAGE(encoder.TryOpen(device.get(), kW, kH, kFps, 24000, 1), encoder.FaultReason());
        REQUIRE(encoder.RegisterSlot(texture.get(), kW, kH));
        for (uint64_t t = 0; t < 30; ++t) {
            const auto au = encoder.EncodeSlot(0, kW, kH, t);
            REQUIRE_MESSAGE(au.ok, encoder.FaultReason());
            encoder.UnlockLast();
        }
        if (lose_frame) encoder.TestLoseFrame();
        const int64_t started = QpcNow();
        encoder.Close();
        return (QpcNow() - started) * 1000 / QpcFrequency();
    };

    generation(false);  // the runtime's one-time allocations
    const ProcessUsage before = SampleProcessUsage();
    for (int i = 0; i < 3; ++i) CHECK(generation(false) < 500);
    const ProcessUsage clean = SampleProcessUsage();

    constexpr int  kLeaks  = 4;
    const uint32_t leaked0 = EncodersLeaked();
    for (int i = 0; i < kLeaks; ++i) {
        const int64_t close_ms = generation(true);
        CHECK(close_ms >= 2000);  // waited kCloseWaitMs for the frame
        CHECK(close_ms < 3500);   // and no longer
    }
    CHECK(EncodersLeaked() == leaked0 + kLeaks);
    const ProcessUsage leaked = SampleProcessUsage();
    CHECK(generation(false) < 500);  // the GPU still records after the leaks

    auto per = [](double a, double b) { return (b - a) / kLeaks; };
    MESSAGE("3 clean generations: private " << clean.private_mb - before.private_mb << " MB, gpu "
                                            << clean.gpu_mb - before.gpu_mb << " MB, threads "
                                            << int(clean.threads) - int(before.threads) << ", handles "
                                            << int(clean.handles) - int(before.handles));
    MESSAGE("per leaked 1080p session: private " << per(clean.private_mb, leaked.private_mb) << " MB, gpu "
                                                << per(clean.gpu_mb, leaked.gpu_mb) << " MB, threads "
                                                << per(clean.threads, leaked.threads) << ", handles "
                                                << per(clean.handles, leaked.handles));
}

namespace {
// Keeps every compute unit of `device`'s GPU busy until the OS resets it (TDR): each thread spins
// on a UAV value nothing ever writes, which no compiler or driver can prove finite.
bool HangGpu(ID3D11Device* device, std::string& error) {
    static const char kShader[] =
        "RWStructuredBuffer<uint> buf : register(u0);\n"
        "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
        "    [allow_uav_condition] while (buf[0] != 0xDEADBEEF) InterlockedAdd(buf[1 + id.x % 63], 1);\n"
        "}\n";
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    const auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!compile) return error = "no d3dcompiler_47.dll", false;
    winrt::com_ptr<ID3DBlob> code, messages;
    if (FAILED(compile(kShader, sizeof(kShader) - 1, "hang", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                       code.put(), messages.put())))
        return error = messages ? static_cast<const char*>(messages->GetBufferPointer()) : "compile failed", false;
    winrt::com_ptr<ID3D11ComputeShader> shader;
    if (FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, shader.put())))
        return error = "CreateComputeShader failed", false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth           = 64 * sizeof(uint32_t);
    bd.Usage               = D3D11_USAGE_DEFAULT;
    bd.BindFlags           = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(uint32_t);
    const uint32_t               zeros[64]{};  // buf[0] never becomes the exit value
    const D3D11_SUBRESOURCE_DATA init{zeros, 0, 0};
    winrt::com_ptr<ID3D11Buffer> buffer;
    if (FAILED(device->CreateBuffer(&bd, &init, buffer.put()))) return error = "CreateBuffer failed", false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format             = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension      = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 64;
    winrt::com_ptr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateUnorderedAccessView(buffer.get(), &ud, uav.put())))
        return error = "CreateUnorderedAccessView failed", false;
    winrt::com_ptr<ID3D11DeviceContext> context;
    device->GetImmediateContext(context.put());
    context->CSSetShader(shader.get(), nullptr, 0);
    ID3D11UnorderedAccessView* uavs[] = {uav.get()};
    context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    context->Dispatch(4096, 1, 1);
    context->Flush();
    return true;
}
}  // namespace

// The crash this guards against, for real: AMF records on the AMD GPU, another device hangs that GPU,
// the encoder stops returning frames while the device still says S_OK, Close must not Terminate it,
// then the OS resets the GPU and a new encoder records again; the hang gate's encprobe child runs
// during and after the hang. Hangs the GPU until a TDR (TdrDelay seconds, 2 by default): opt-in
// only, `ombra-tests --gpu --no-skip -tc="gpu-hang*"`.
TEST_CASE("gpu-hang: AMF survives a real GPU hang and the reset after it" * doctest::test_suite("gpu") *
          doctest::skip()) {
    const auto amd = AmdAdapter();
    if (!amd) {
        MESSAGE("no AMD adapter: skipped");
        return;
    }
    constexpr uint32_t kW = 1920, kH = 1080, kFps = 60;
    struct Session {
        winrt::com_ptr<ID3D11Device>        device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        winrt::com_ptr<ID3D11Texture2D>     texture;
        std::unique_ptr<AmfEncoder>         encoder = std::make_unique<AmfEncoder>();
    };
    auto open = [&](Session& s) {
        std::string error;
        REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(amd->luid, s.device, s.context, error), error);
        s.device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kW;
        td.Height = kH;
        td.MipLevels = td.ArraySize = 1;
        td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        REQUIRE(SUCCEEDED(s.device->CreateTexture2D(&td, nullptr, s.texture.put())));
        REQUIRE_MESSAGE(s.encoder->TryOpen(s.device.get(), kW, kH, kFps, 24000, 1), s.encoder->FaultReason());
        REQUIRE(s.encoder->RegisterSlot(s.texture.get(), kW, kH));
    };
    auto ms_since = [](int64_t qpc) { return (QpcNow() - qpc) * 1000 / QpcFrequency(); };

    Session live;
    open(live);
    uint64_t tick = 0;
    for (; tick < 30; ++tick) {
        REQUIRE(live.encoder->EncodeSlot(0, kW, kH, tick).ok);
        live.encoder->UnlockLast();
    }

    winrt::com_ptr<ID3D11Device>        hang_device;
    winrt::com_ptr<ID3D11DeviceContext> hang_context;
    std::string                         error;
    REQUIRE_MESSAGE(CreateD3D11DeviceOnAdapter(amd->luid, hang_device, hang_context, error), error);
    const int64_t hung_at = QpcNow();
    REQUIRE_MESSAGE(HangGpu(hang_device.get(), error), error);

    // Recording goes on as the pacer would, until the encoder gives up on a frame.
    bool faulted = false;
    while (!faulted && ms_since(hung_at) < 30000) {
        const int64_t asked = QpcNow();
        const auto    au    = live.encoder->EncodeSlot(0, kW, kH, tick++);
        if (au.ok) live.encoder->UnlockLast();
        faulted = !au.ok;
        if (!faulted && ms_since(asked) < 16) Sleep(16);
    }
    const HRESULT removed_at_fault = live.device->GetDeviceRemovedReason();
    MESSAGE("encoder fault " << ms_since(hung_at) << " ms after the hang: " << live.encoder->FaultReason()
                             << "  device hr=0x" << std::hex << removed_at_fault << std::dec);
    REQUIRE(faulted);

    const uint32_t leaked_before = EncodersLeaked();
    const int64_t  close_at      = QpcNow();
    live.encoder->Close();  // 0.2.2 crashed in amdxx64 here
    MESSAGE("Close took " << ms_since(close_at) << " ms, leaked " << EncodersLeaked() - leaked_before
                          << ", device hr=0x" << std::hex << live.device->GetDeviceRemovedReason() << std::dec);

    // The hang gate's first probe runs at once after the leak, likely while the GPU is still hung:
    // the child must come back (any verdict but a pass while hung), never strand the parent.
    EncoderHealthRequest probe;
    probe.backend = EncoderBackend::Amf;
    probe.luid    = amd->luid;
    probe.width   = kW;
    probe.height  = kH;
    probe.fps     = kFps;
    probe.kbps    = 24000;
    const bool hung_at_probe = hang_device->GetDeviceRemovedReason() == S_OK;
    const auto first         = CheckEncoderHealth(probe, nullptr);
    MESSAGE("probe during the hang (" << std::string(hung_at_probe ? "still hung" : "already reset") << "): "
                                      << std::string(HealthVerdictName(first.verdict)) << " in " << first.elapsed_ms
                                      << " ms, lingering=" << first.lingering << ", " << first.detail);
    CHECK(first.elapsed_ms < 25000);

    // The reset: the hanging device is removed within TdrDelay.
    while (hang_device->GetDeviceRemovedReason() == S_OK && ms_since(hung_at) < 60000) Sleep(100);
    MESSAGE("hang device removed " << ms_since(hung_at) << " ms after the hang, hr=0x" << std::hex
                                   << hang_device->GetDeviceRemovedReason() << std::dec);
    REQUIRE_MESSAGE(hang_device->GetDeviceRemovedReason() != S_OK, "no reset within 60 s (TDR off?)");
    // The leaked session's driver threads live through the reset: a late crash in them lands here.
    Sleep(5000);

    // The gate's next probe, after the reset, passes: the gate opens without x264 in between.
    const auto after = CheckEncoderHealth(probe, nullptr);
    MESSAGE("probe after the reset: " << std::string(HealthVerdictName(after.verdict)) << " in " << after.elapsed_ms
                                      << " ms, lingering=" << after.lingering << ", " << after.detail);
    CHECK(after.verdict == HealthVerdict::kPassed);
    CHECK_FALSE(after.lingering);

    // What a rebuild after the reset does: a new device and encoder record again.
    Session next;
    open(next);
    for (uint64_t t = 0; t < 30; ++t) {
        const auto au = next.encoder->EncodeSlot(0, kW, kH, t);
        REQUIRE_MESSAGE(au.ok, next.encoder->FaultReason());
        next.encoder->UnlockLast();
    }
    next.encoder->Close();
    live.encoder.reset();  // its second Close is a no-op
}

}  // namespace ombra::test

