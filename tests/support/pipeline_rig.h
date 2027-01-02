// The real pipeline without a screen: PipelineSupervisor, the pacer, the encoder, the ring and DoSave all
// run for real, fed by SyntheticCapture, and what a saved clip must look like.
#pragma once

#include <doctest/doctest.h>

#include "support/audio_analysis.h"
#include "support/media_probe.h"
#include "support/synthetic_capture.h"
#include "support/test_env.h"

#include "ombra/audio_tracks.h"
#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/supervisor.h"
#include "ombra/util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iterator>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

using namespace std::chrono_literals;

inline constexpr uint32_t kFps          = 60;
inline constexpr uint32_t kBitrateKbps  = 8000;
inline constexpr uint32_t kKeyframeSec  = 1;
inline constexpr uint32_t kRate         = 48000;
inline constexpr size_t   kPacketFrames = 480;

template <class Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(20ms);
    }
    return pred();
}

class PipelineRig {
public:
    explicit PipelineRig(const std::wstring& name, const EncoderOptions& encoder_opts = {})
        : scene(std::make_shared<SyntheticScene>()),
          supervisor(kFps, kBitrateKbps, kKeyframeSec, &ring, encoder_opts) {
        ring.Init(64u << 20, 16u << 20);
        audio.SetSources({{"Tone", "tone"}}, /*full_mix=*/false);
        audio.Start();  // real QPC here, so the hub encodes in the background as the engine does
        scene->present_fps = kFps;
        supervisor.SetCaptureFactory([s = scene] { return std::make_unique<SyntheticCapture>(s); });
#ifndef _WIN32
        // No GPU is picked on Linux yet: the CPU encoder, and Mesa drawing on the CPU too.
        supervisor.SetAdapterResolver(
            [](const AdapterId*, const AdapterId*) {
                return std::optional<EncodeAdapter>({.backend = EncoderBackend::X264, .description = L"software"});
            },
            1h);
#endif

        ctx.ring                = &ring;
        ctx.audio               = &audio;
        ctx.fps                 = kFps;
        ctx.buffer_seconds      = 3.0;
        ctx.out_path            = TestOutputPath(L"pipeline\\" + name + L".mp4");
        ctx.save_overlap_policy = "overlap";
        ctx.supervisor          = &supervisor;
    }

    ~PipelineRig() {
        audio_running_.store(false);
        if (audio_thread_.joinable()) audio_thread_.join();
        supervisor.Stop();
    }

    void Start() {
        supervisor.Start([this](const IVideoEncoder::AccessUnit& au, const Tick& tick) {
            ring.Append(au.data, au.size, tick.qpc, tick.index, au.is_keyframe);
        });
    }

    // Stands in for WASAPI: 10 ms packets stamped by QPC on one continuous timeline, silence until
    // the first white frame was presented, a 1 kHz tone from that exact QPC on. Runs 100 ms behind
    // real time so the flash QPC is always known before the packet covering it is built.
    void StartAudio() {
        audio_running_.store(true);
        audio_thread_ = std::thread([this] {
            const int64_t        freq   = QpcFrequency();
            const int64_t        origin = QpcNow();
            uint64_t             frame  = 0;
            std::vector<int16_t> packet(kPacketFrames * 2);
            while (audio_running_.load()) {
                const int64_t packet_qpc = origin + static_cast<int64_t>(frame) * freq / kRate;
                if (QpcNow() < packet_qpc + freq / 10) {
                    std::this_thread::sleep_for(2ms);
                    continue;
                }
                const int64_t onset = scene->first_flash_present_qpc.load();
                for (size_t i = 0; i < kPacketFrames; ++i) {
                    const int64_t sample_qpc = origin + static_cast<int64_t>(frame + i) * freq / kRate;
                    int16_t       s          = 0;
                    if (onset != 0 && sample_qpc >= onset) {
                        const double phase = 2.0 * std::numbers::pi * 1000.0 * double(frame + i) / kRate;
                        s = static_cast<int16_t>(std::lround(0.5 * 32767.0 * std::sin(phase)));
                    }
                    packet[i * 2]     = s;
                    packet[i * 2 + 1] = s;
                }
                audio.Append(0, packet.data(), packet.size(), packet_qpc);
                frame += kPacketFrames;
            }
        });
    }

    ReplaySaveResult SaveFiles(int64_t t_end) {
        ctx.save_in_flight.store(true);
        StdoutSilencer quiet;
        return DoSave(&ctx, t_end);
    }

    SaveOutcome Save(int64_t t_end) { return SaveFiles(t_end).outcome; }

    std::wstring SavedPath() {
        std::lock_guard<std::mutex> lock(ctx.last_save_mutex);
        return ctx.last_save_path;
    }

    Ring                            ring;
    AudioTrackHub audio{QpcNow(), QpcFrequency(), 128, AudioTrackHub::SizeFor(30.0, 128, 0)};
    std::shared_ptr<SyntheticScene> scene;
    PipelineSupervisor              supervisor;
    SaveContext                     ctx;

private:
    std::atomic<bool> audio_running_{false};
    std::thread       audio_thread_;
};

// Mean of B, G and R over a centred 16x16 block.
inline double CentreLevel(const VideoBgra& video, size_t frame) {
    const uint32_t x0 = video.width / 2 - 8, y0 = video.height / 2 - 8;
    const uint8_t* px = video.Frame(frame);
    double         sum = 0;
    for (uint32_t y = y0; y < y0 + 16; ++y)
        for (uint32_t x = x0; x < x0 + 16; ++x) {
            const size_t o = (size_t(y) * video.width + x) * 4;
            sum += px[o] + px[o + 1] + px[o + 2];
        }
    return sum / (16.0 * 16.0 * 3.0);
}

// Fresh slots are this blue. The pacer holds a segment's first encode until the source's first
// present, so a blue frame in a clip means a never-drawn slot reached the encoder.
inline constexpr float kFreshSlotBlue[4] = {0.0f, 0.0f, 1.0f, 1.0f};

inline void UseFreshSlotMarker(SyntheticScene& scene) {
    std::copy(std::begin(kFreshSlotBlue), std::end(kFreshSlotBlue), scene.fresh_slot_rgba);
}

inline bool IsMarkerBlue(const uint8_t* bgra) { return bgra[0] > 150 && bgra[1] < 100 && bgra[2] < 100; }
inline bool IsWhite(const uint8_t* bgra) { return bgra[0] > 200 && bgra[1] > 200 && bgra[2] > 200; }

// No marker frame may lead the clip (see kFreshSlotBlue), and every frame must be white at the
// centre and the bottom-right corner: a black one means the encoder read a frame the scaler hadn't
// drawn.
inline void CheckAllWhite(const VideoBgra& video) {
    auto centre = [&](size_t f) {
        return video.Frame(f) + ((size_t(video.height) / 2) * video.width + video.width / 2) * 4;
    };
    auto corner = [&](size_t f) { return video.Frame(f) + (size_t(video.width) * video.height - 1) * 4; };
    size_t lead = 0;
    while (lead < video.FrameCount() && IsMarkerBlue(centre(lead)) && IsMarkerBlue(corner(lead))) ++lead;
    CHECK_MESSAGE(lead == 0, "clip opens on " << lead << " never-drawn frames");
    REQUIRE(lead < video.FrameCount());
    for (size_t f = lead; f < video.FrameCount(); ++f) {
        CAPTURE(f);
        CHECK(IsWhite(centre(f)));
        CHECK(IsWhite(corner(f)));
    }
}

inline void CheckCleanVideo(const std::wstring& file, uint32_t width, uint32_t height, const char* codec_name) {
    const ProbeInfo probe = Probe(file);
    REQUIRE_MESSAGE(probe.ok, probe.error);
    const auto video = probe.Of("video");
    REQUIRE(video.size() == 1);
    CHECK(video[0].codec_name == codec_name);
    CHECK(video[0].width == width);
    CHECK(video[0].height == height);
    CHECK(video[0].color_range == "tv");
    CHECK(video[0].color_primaries == "bt709");
    const std::string errors = DecodeErrors(file);
    CHECK_MESSAGE(errors.empty(), "ffmpeg decode errors: " << errors);
}

inline void CheckCleanH264(const std::wstring& file, uint32_t width, uint32_t height) {
    CheckCleanVideo(file, width, height, "h264");
}

}  // namespace ombra::test
