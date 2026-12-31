// From the pacer to a file on the real clock, without a GPU: a fake source paces an encoder that hands
// out a real H.264 stream, the ring keeps it, a save writes it while the pacer still runs, and
// ffprobe/ffmpeg judge the clip.
//
// Not covered here: capture and hardware encoding (pipeline_gpu_tests.cpp).

#include <doctest/doctest.h>

#include "support/audio_analysis.h"
#include "support/fake_capture.h"
#include "support/h264_fixture.h"
#include "support/media_probe.h"
#include "support/test_env.h"

#include "ombra/audio_tracks.h"
#include "ombra/encoder.h"
#include "ombra/pacer.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/save_context.h"
#include "ombra/util.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

using namespace std::chrono_literals;

constexpr uint32_t kRate = 48000;

// The fixture's stream, one access unit per frame asked for. Like a real encoder it goes on where it
// stopped after skipped ticks: a P-frame needs the one before it.
class FixtureEncoder final : public IVideoEncoder {
public:
    bool Open(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return true; }
    bool TryOpen(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return true; }
    VideoCodec Codec() const override { return VideoCodec::H264; }
    const std::vector<uint8_t>& SequenceParams() const override { return StandardFixture().sps_pps; }
    bool RegisterSlot(GpuTexture*, uint32_t, uint32_t) override { return true; }
    AccessUnit EncodeSlot(uint32_t, uint32_t, uint32_t, uint64_t) override {
        const auto& aus = StandardFixture().aus;
        if (stall_at && next_ == *stall_at) std::this_thread::sleep_for(300ms);
        const auto& au = aus[next_++ % aus.size()];
        return {au.annexb.data(), au.annexb.size(), au.idr, true};
    }
    void UnlockLast() override {}
    bool Faulted() const override { return false; }
    const std::string& FaultReason() const override { return reason_; }
    void Close() override {}

    std::optional<size_t> stall_at;  // set before the pacer starts: this frame takes 300 ms

private:
    size_t      next_ = 0;
    std::string reason_;
};

}  // namespace

TEST_CASE("pipeline: a clip saved while the pacer runs plays in real time, with its sound in place") {
    FixtureEncoder encoder;
    SUBCASE("a steady encoder") {}
    SUBCASE("an encoder that stalls inside the clip") { encoder.stall_at = 130; }

    const H264Fixture& fx = StandardFixture();
    Ring ring;
    ring.Init(32u << 20, 8u << 20);
    auto params          = std::make_shared<SegmentParams>();
    params->codec_header = encoder.SequenceParams();
    params->width        = fx.width;
    params->height       = fx.height;
    ring.SetBaseSegmentParams(params);

    const int64_t freq = QpcFrequency();
    const int64_t origin = QpcNow();
    AudioTrackHub hub(origin, freq, 192, AudioTrackHub::SizeFor(70.0, 192, 0));
    const size_t  game = hub.SetSources({{"Game", "game", 0.0}}).front();

    struct Submitted {
        Tick tick;
        bool key = false;
    };
    std::mutex             mutex;
    std::vector<Submitted> submitted;

    FakeSource source;
    source.fresh_each_claim.store(true);
    source.Publish();
    Pacer pacer;
    pacer.Start(source, encoder, fx.fps, [&](const IVideoEncoder::AccessUnit& au, const Tick& tick) {
        ring.Append(au.data, au.size, tick.qpc, tick.index, au.is_keyframe, tick.repeated);
        std::lock_guard<std::mutex> lock(mutex);
        submitted.push_back({tick, au.is_keyframe});
    });
    std::this_thread::sleep_for(3200ms);

    // Silence, then a tone for the last second. Stamped with the real clock but handed over in one go:
    // the hub's own thread, which would want it live, stays off.
    const int64_t        t_end = QpcNow();
    const int64_t        tone  = t_end - freq;
    std::vector<int16_t> packet(480 * 2);
    for (int64_t f = -((t_end - origin) * kRate / freq / 480) * 480; f < 0; f += 480) {
        const int64_t qpc = t_end + f * freq / kRate;
        for (int i = 0; i < 480; ++i) {
            const double s = f < -int64_t{kRate} ? 0.0 : std::sin(2.0 * std::numbers::pi * 1000.0 * double(f + i) / kRate);
            packet[i * 2] = packet[i * 2 + 1] = static_cast<int16_t>(std::lround(16000.0 * s));
        }
        hub.Append(game, packet.data(), packet.size(), qpc);
    }

    SaveContext ctx;
    ctx.ring                = &ring;
    ctx.audio               = &hub;
    ctx.fps                 = fx.fps;
    ctx.buffer_seconds      = 2.0;
    ctx.out_path            = TestOutputPath(encoder.stall_at ? L"pipeline\\stall.mp4" : L"pipeline\\steady.mp4");
    ctx.save_overlap_policy = "overlap";
    ctx.save_in_flight.store(true);
    ReplaySaveResult saved;
    {
        StdoutSilencer quiet;
        saved = DoSave(&ctx, t_end);
    }
    const uint64_t ticks_at_save = pacer.TicksSubmitted();
    std::this_thread::sleep_for(100ms);
    CHECK(pacer.TicksSubmitted() > ticks_at_save);  // the save didn't hold the pacer
    pacer.Stop();
    REQUIRE(saved.outcome == SaveOutcome::kSaved);

    // What the clip should hold: all of the last 2 s, so from the newest key frame before them.
    std::vector<Submitted> expected;
    for (const auto& s : submitted) {
        if (s.tick.qpc >= t_end) break;
        if (s.key && s.tick.qpc <= t_end - 2 * freq) expected.clear();
        expected.push_back(s);
    }
    REQUIRE(expected.size() > 30);
    REQUIRE(expected.front().key);
    const Tick   first  = expected.front().tick;
    const double real_s = double(expected.back().tick.qpc - first.qpc) / double(freq);
    CHECK(real_s >= 1.9);
    const double frame  = 1.0 / fx.fps;

    const ProbeInfo info = Probe(saved.path);
    REQUIRE_MESSAGE(info.ok, info.error);
    REQUIRE(info.Of("video").size() == 1);
    REQUIRE(info.Of("audio").size() == 1);
    CHECK(info.Of("video")[0].codec_name == "h264");
    CHECK(info.Of("video")[0].width == fx.width);
    const std::string errors = DecodeErrors(saved.path);
    CHECK_MESSAGE(errors.empty(), "ffmpeg decode errors: " << errors);

    // The frame being encoded at t_end may have missed the save.
    const VideoFrames frames = ProbeVideoFrames(saved.path);
    MESSAGE(frames.count << " frames, played " << frames.last_pts_s << " s, real " << real_s << " s, "
                         << pacer.ResyncCount() << " resyncs");
    CHECK(frames.first_is_key);
    CHECK(frames.first_pts_s == doctest::Approx(0.0));
    CHECK(frames.count <= expected.size());
    CHECK(frames.count + 1 >= expected.size());
    CHECK(std::abs(frames.last_pts_s - real_s) < 2.5 * frame);
    if (encoder.stall_at) {
        CHECK(pacer.ResyncCount() > 0);
        CHECK(double(frames.count) * frame < real_s - 0.2);  // the stall is a held frame, not a cut
    }

    const Pcm  pcm   = DecodeAudio(saved.path, 0);
    const auto onset = FirstFrameAbove(pcm, 0.1);
    REQUIRE(onset.has_value());
    const double heard_s = double(*onset) / pcm.sample_rate;
    const double tone_s  = double(tone - first.qpc) / double(freq);
    MESSAGE("tone at " << heard_s << " s, expected " << tone_s << " s");
    CHECK(std::abs(heard_s - tone_s) < 0.03);  // one AAC frame is 21 ms
}

}  // namespace ombra::test
