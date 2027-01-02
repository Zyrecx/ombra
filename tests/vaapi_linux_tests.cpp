// The VAAPI encoder. Only a computer with an AMD or Intel GPU can encode; the others check how it refuses.

#include "support/pipeline_rig.h"

#include "ombra/gpu_linux.h"
#include "ombra/gpus_linux.h"
#include "ombra/vaapi_encoder.h"

#include <memory>
#include <string>

namespace ombra::test {

TEST_CASE("vaapi: a device without a GPU is refused with a reason") {
    std::string error;
    const auto  device = GpuDevice::Open({}, error);
    REQUIRE_MESSAGE(device, error);
    VaapiEncoder encoder;
    CHECK_FALSE(encoder.TryOpen(device.get(), 320, 180, 60, 8000, 1));
    CHECK(encoder.Faulted());
    CHECK(encoder.FaultReason() == "VAAPI needs a GPU");
}

TEST_CASE("vaapi: AV1 records H.264, the others what was asked") {
    const VaapiEncoder encoder;
    CHECK(encoder.CodecFor(VideoCodec::AV1) == VideoCodec::H264);
    CHECK(encoder.CodecFor(VideoCodec::HEVC) == VideoCodec::HEVC);
    CHECK(encoder.CodecFor(VideoCodec::H264) == VideoCodec::H264);
}

TEST_CASE("gpu: every AMD and Intel GPU records a clean clip through VAAPI" * doctest::test_suite("gpu")) {
    VideoCodec codec = VideoCodec::H264;
    SUBCASE("H.264") {}
    SUBCASE("HEVC") { codec = VideoCodec::HEVC; }
    int tried = 0;
    for (const AdapterFacts& gpu : ListGpus("primary")) {
        const auto pick = PickGpu({gpu}, "auto", nullptr, nullptr);
        if (!pick || pick->backend != EncoderBackend::Vaapi) continue;
        ++tried;
        EncoderOptions options;
        options.codec = codec;
        PipelineRig rig(L"vaapi-" + std::to_wstring(tried) + (codec == VideoCodec::HEVC ? L"-hevc" : L"-h264"), options);
        rig.supervisor.SetAdapterResolver([&](const AdapterId*, const AdapterId*) { return pick; }, 1h);
        rig.Start();
        std::this_thread::sleep_for(3500ms);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Vaapi);  // not the CPU instead
        CHECK(rig.supervisor.CurrentParams().codec == codec);
        REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
        CHECK(DecodeErrors(rig.SavedPath()) == "");
        const VideoFrames frames = ProbeVideoFrames(rig.SavedPath());
        CHECK(frames.first_is_key);
        CHECK(frames.count >= 3 * kFps - 2);
        CHECK(rig.supervisor.RebuildCount() == 0);
    }
    if (!tried) MESSAGE("no AMD or Intel GPU here");
}

}  // namespace ombra::test
