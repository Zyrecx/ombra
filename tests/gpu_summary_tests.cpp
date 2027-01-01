// What the startup GPU probe found and the rules over it (gpu_summary.h), and the GPU and codec the
// settings come to on it (config.h). Headless, no GPU.

#include <doctest/doctest.h>

#include "ombra/config.h"
#include "ombra/gpu_summary.h"

namespace ombra::test {

namespace {

AdapterId Gpu(uint32_t id) {
#ifdef _WIN32
    return AdapterId{id, 0};
#else
    return AdapterId{id};
#endif
}

}  // namespace

TEST_CASE("MixedOutputOwnership: more than one GPU drives a display") {
    std::vector<AdapterFacts> gpus(3);
    CHECK_FALSE(MixedOutputOwnership(gpus));  // a headless box
    gpus[1].output_devices = {L"DISPLAY1", L"DISPLAY3"};
    CHECK_FALSE(MixedOutputOwnership(gpus));
    gpus[0].output_devices = {L"DISPLAY2"};
    CHECK(MixedOutputOwnership(gpus));
}

TEST_CASE("ClassifyForEncoder: topology follows the recording adapter, not the vendor") {
    StartupGpuSummary summary;
    summary.encoder_available  = true;
    summary.display_owner_luid = Gpu(2);
    CHECK(ClassifyForEncoder(summary, Gpu(2)) == Topology::T1);  // e.g. AMF on the panel's iGPU
    CHECK(ClassifyForEncoder(summary, Gpu(1)) == Topology::T2);  // NVENC with the panel on the iGPU
    CHECK(ClassifyForEncoder(summary, AdapterId{}) == Topology::T5);  // nothing built yet / no encoder
    summary.encoder_available = false;
    CHECK(ClassifyForEncoder(summary, Gpu(2)) == Topology::T5);
}

TEST_CASE("PickRecordingGpu mirrors auto: the GPU that drives the display, else NVIDIA, AMD, CPU") {
    std::vector<RecordingGpuCaps> gpus = {{"nvidia", true}, {"amd", true, 64, 16, true}, {"cpu"}};
    const RecordingGpuCaps* g = PickRecordingGpu(gpus, "auto");
    REQUIRE(g);
    CHECK(g->vendor == "amd");
    CHECK(PickRecordingGpu(gpus, "nvidia")->vendor == "nvidia");
    // The panel at 1080p with AV1 and the h264 rule: the codec the AMD GPU records, not NVIDIA's AV1.
    CHECK(RecordedCodec(gpus, "auto", "av1", "h264", {1920, 1080}) == VideoCodec::H264);
    CHECK(RecordedCodec(gpus, "nvidia", "av1", "h264", {1920, 1080}) == VideoCodec::AV1);
    gpus[1].drives_display = false;
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "nvidia");
    // The CPU never counts as the display's GPU.
    gpus = {{"amd", true}, {"cpu", false, 1, 1, true}};
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "amd");
}

TEST_CASE("PickRecordingGpu: Intel after AMD, by name, and its HEVC only when the probe passed it") {
    std::vector<RecordingGpuCaps> gpus = {{"nvidia", true}, {"intel", false, 1, 1, true}, {"cpu"}};
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "intel");
    CHECK(PickRecordingGpu(gpus, "intel")->vendor == "intel");
    CHECK(RecordedCodec(gpus, "auto", "hevc", "pad", {1920, 1080}) == VideoCodec::H264);
    gpus[1].hevc = true;
    CHECK(RecordedCodec(gpus, "auto", "hevc", "pad", {1920, 1080}) == VideoCodec::HEVC);
    gpus[1].drives_display = false;
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "nvidia");
    gpus = {{"amd", true}, {"intel", true}, {"cpu"}};
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "amd");
    // Named but not listed (no Intel GPU, or its probe failed): auto, as PickEncodeAdapter.
    gpus = {{"nvidia", true}, {"cpu"}};
    CHECK(PickRecordingGpu(gpus, "intel")->vendor == "nvidia");
}

TEST_CASE("PickRecordingGpu passes over a GPU whose driver is too old, as the supervisor does") {
    // HDMI on the RTX, its driver below every NVENC API: auto records on the AMD GPU.
    std::vector<RecordingGpuCaps> gpus = {{"nvidia", false, 1, 1, true, false}, {"amd", true, 64, 16}, {"cpu"}};
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "amd");
    CHECK(RecordedCodec(gpus, "auto", "av1", "pad", {1920, 1080}) == VideoCodec::AV1);
    // Named, it falls back to the CPU like the encoder does.
    CHECK(PickRecordingGpu(gpus, "nvidia")->vendor == "cpu");
    gpus.erase(gpus.begin() + 1);
    CHECK(PickRecordingGpu(gpus, "auto")->vendor == "cpu");
}

}  // namespace ombra::test
