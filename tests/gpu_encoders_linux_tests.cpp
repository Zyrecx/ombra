// The GPU encoders, VAAPI and NVENC. Only a computer with a GPU can encode; the others check how they refuse.

#include "support/pipeline_rig.h"

#include "ombra/gpu_linux.h"
#include "ombra/gpus_linux.h"
#include "ombra/nvenc.h"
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

// Without the driver there is no library; with it, the software GPU has no CUDA device.
TEST_CASE("nvenc: a device that isn't NVIDIA's is refused with a reason") {
    std::string error;
    const auto  device = GpuDevice::Open({}, error);
    REQUIRE_MESSAGE(device, error);
    const auto encoder = CreateNvencEncoder();
    CHECK_FALSE(encoder->TryOpen(device.get(), 320, 180, 60, 8000, 1));
    CHECK(encoder->Faulted());
    CHECK_FALSE(encoder->FaultReason().empty());
    CHECK_FALSE(encoder->FaultCode().empty());
    encoder->Close();
}

TEST_CASE("gpu: every GPU records a clean clip with its own encoder" * doctest::test_suite("gpu")) {
    VideoCodec codec = VideoCodec::H264;
    SUBCASE("H.264") {}
    SUBCASE("HEVC") { codec = VideoCodec::HEVC; }
    SUBCASE("AV1") { codec = VideoCodec::AV1; }
    int tried = 0;
    for (AdapterFacts gpu : ListGpus("primary")) {
        gpu.asleep      = false;  // this test may wake it
        const auto pick = PickGpu({gpu}, "auto", nullptr, nullptr);
        if (!pick || pick->backend == EncoderBackend::X264) continue;
        if (codec == VideoCodec::AV1 && pick->backend == EncoderBackend::Vaapi) continue;  // records H.264
        ++tried;
        CAPTURE(BackendName(pick->backend));
        EncoderOptions options;
        options.codec = codec;
        PipelineRig rig(L"gpu-encoder-" + std::to_wstring(tried) + L"-" + std::to_wstring(static_cast<int>(codec)), options);
        rig.supervisor.SetAdapterResolver([&](const AdapterId*, const AdapterId*) { return pick; }, 1h);
        rig.Start();
        std::this_thread::sleep_for(3500ms);
        CHECK(rig.supervisor.CurrentEncodeAdapter().backend == pick->backend);  // not the CPU instead
        // An older NVIDIA GPU records H.264 when it lacks the codec asked for.
        const VideoCodec recorded = rig.supervisor.CurrentParams().codec;
        if (recorded != codec) MESSAGE("this GPU recorded H.264 instead");
        CHECK((recorded == codec || (pick->backend == EncoderBackend::Nvenc && recorded == VideoCodec::H264)));
        REQUIRE(rig.Save(QpcNow()) == SaveOutcome::kSaved);
        CHECK(DecodeErrors(rig.SavedPath()) == "");
        const VideoFrames frames = ProbeVideoFrames(rig.SavedPath());
        CHECK(frames.first_is_key);
        CHECK(frames.count >= 3 * kFps - 2);
        CHECK(rig.supervisor.RebuildCount() == 0);
    }
    if (!tried) MESSAGE("no GPU here that encodes this");
}

}  // namespace ombra::test
