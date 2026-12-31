// A tool's open clip (clip.h) on a synthetic timeline: a real H.264 stream through the engine's own
// Ring/AudioTrackHub and the fragmented writer, a clock that moves only when the test feeds footage,
// ffprobe/ffmpeg to judge the file.

#include <doctest/doctest.h>

#include "support/audio_analysis.h"
#include "support/fake_pipeline.h"
#include "support/file_blocks.h"
#include "support/h264_fixture.h"
#include "support/media_probe.h"
#include "support/test_env.h"

#include "ombra/audio_tracks.h"
#include "ombra/clip.h"
#include "ombra/config.h"
#include "ombra/events.h"
#include "ombra/files.h"
#include "ombra/json.h"
#include "ombra/mux.h"
#include "ombra/open_recording.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/util.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

constexpr uint32_t kRate         = 48000;
constexpr size_t   kPacketFrames = 480;

class ClipRig {
public:
    explicit ClipRig(const std::wstring& name, size_t capacity = 32u << 20, size_t overshoot = 8u << 20)
        : freq_(QpcFrequency()), origin_(QpcFrequency() * 1000), name_(name) {
        const H264Fixture& fx = StandardFixture();
        ring.Init(capacity, overshoot);
        auto params = std::make_shared<SegmentParams>();
        params->codec_header = fx.sps_pps;
        params->width        = fx.width;
        params->height       = fx.height;
        ring.SetBaseSegmentParams(params);
        ctx.ring           = &ring;
        ctx.fps            = fx.fps;
        ctx.buffer_seconds = 10.0;
        ctx.out_path       = TestOutputPath(L"clip\\" + name + L".mp4");
        RemoveFile(ctx.out_path);
    }

    // Puts the timeline on the real clock, `seconds_ago` of footage ending now (StartClip's threads
    // read QpcNow). Call before feeding.
    void EndNow(double seconds_ago) { origin_ = QpcNow() - static_cast<int64_t>(seconds_ago * freq_); }

    int64_t At(double seconds) const { return origin_ + static_cast<int64_t>(std::llround(seconds * freq_)); }
    int64_t Tick(uint64_t t) const { return origin_ + static_cast<int64_t>(t) * freq_ / StandardFixture().fps; }

    // Audio: one source, a hub sized for `audio_seconds` of reach, never Start()ed.
    void AddAudio(double audio_seconds) {
        hub = std::make_unique<AudioTrackHub>(At(0), freq_, 192, AudioTrackHub::SizeFor(audio_seconds, 192, 0));
        hub->SetSources({{"Game", "game"}}, false);
        ctx.audio = hub.get();
    }

    // Video ticks [fed, until_tick) and, with audio, a 440 Hz tone over the same time.
    void FeedTo(uint64_t until_tick) {
        const H264Fixture& fx = StandardFixture();
        for (; fed < until_tick; ++fed) {
            const auto& au = fx.aus[fed % fx.aus.size()];
            ring.Append(au.annexb.data(), au.annexb.size(), Tick(fed), fed, au.idr);
        }
        if (!hub) return;
        const uint64_t last = until_tick * kRate / fx.fps;
        std::vector<int16_t> packet(kPacketFrames * 2);
        for (; audio_fed < last; audio_fed += kPacketFrames) {
            for (size_t i = 0; i < kPacketFrames; ++i) {
                const double phase = 2.0 * std::numbers::pi * 440.0 * double(audio_fed + i) / kRate;
                packet[i * 2] = packet[i * 2 + 1] = static_cast<int16_t>(std::lround(0.5 * 32767.0 * std::sin(phase)));
            }
            hub->Append(0, packet.data(), packet.size(), At(double(audio_fed) / kRate));
        }
        hub->EncodeThrough(Tick(fed));
    }

    // Crash records in a folder of the test's own, empty.
    void KeepRecords() {
        ctx.open_records_dir = TestOutputPath(L"clip\\" + name_ + L"-records");
        for (const LeftRecording& l : Records()) RemoveFile(l.record);
    }
    std::vector<LeftRecording> Records() const { return ListLeftRecordings(ctx.open_records_dir); }

    std::shared_ptr<ClipSession> Open(double event_s, double before_s, double after_s, SaveOutcome* why = nullptr) {
        ClipRequest req;
        req.event_qpc      = At(event_s);
        req.before_seconds = before_s;
        req.after_seconds  = after_s;
        return ClipSession::Open(&ctx, req, nullptr, why);
    }

    // Runs `clip` to its end. Each wait feeds 0.1 s more footage (up to `feed_limit_s`) and moves
    // the clock 0.1 s; `on_wait` sees the clock first.
    ClipSession::Result Run(ClipSession& clip, double feed_limit_s,
                            const std::function<void(double now_s)>& on_wait = {}) {
        const uint64_t limit = static_cast<uint64_t>(std::llround(feed_limit_s * StandardFixture().fps));
        int waits = 0;
        return clip.Run([&] { return At(now_s); },
                        [&] {
                            REQUIRE(++waits < 100000);
                            if (on_wait) on_wait(now_s);
                            now_s += 0.1;
                            FeedTo((std::min)(limit, static_cast<uint64_t>(std::llround(now_s * StandardFixture().fps))));
                        });
    }

    Ring                           ring;
    SaveContext                    ctx;
    std::unique_ptr<AudioTrackHub> hub;
    uint64_t                       fed       = 0;
    uint64_t                       audio_fed = 0;
    double                         now_s     = 0;

private:
    int64_t      freq_;
    int64_t      origin_;
    std::wstring name_;
};

}  // namespace

TEST_CASE("clip: tails live footage from before the event to after it") {
    ClipRig rig(L"tail");
    rig.FeedTo(180);  // 0..3 s
    rig.now_s = 3.0;
    auto clip = rig.Open(3.0, 2.0, 2.0);
    REQUIRE(clip);
    CHECK_FALSE(rig.ctx.save_in_flight.load());  // never the user's save slot
    CHECK(ClipsOpen(&rig.ctx));
    const ClipSession::Result r = rig.Run(*clip, 10.0);
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.end == ClipEnd::kReached);
    CHECK(r.seconds == doctest::Approx(4.0));
    CHECK(ProbeVideoFrames(r.path).count == 240);  // ticks 60..299: 1 s .. 5 s
    CHECK(DecodeErrors(r.path).empty());
    CHECK_FALSE(clip->Extend(rig.At(9.0)));  // it ended: the caller opens a new clip
    CHECK(ClipsOpen(&rig.ctx));               // until its thread is done with the context
    clip->Close();
    CHECK_FALSE(ClipsOpen(&rig.ctx));
}

TEST_CASE("clip: markers from its first frame to its end become chapters, though the ring let them go") {
    MarkerTimeline timeline;
    ClipRig rig(L"markers");
    rig.ctx.markers = &timeline;
    auto place = [&](double at_s, const char* label, double oldest_s) {
        Marker m;
        m.qpc   = rig.At(at_s);
        m.label = label;
        REQUIRE(timeline.Add(m, "command line", rig.At(oldest_s)) == MarkerTimeline::AddResult::kAdded);
    };
    rig.FeedTo(180);
    rig.now_s = 3.0;
    place(2.0, "Before", 0.0);
    auto clip = rig.Open(3.0, 2.0, 2.0);  // ticks 60..299: 1 s .. 5 s
    REQUIRE(clip);
    bool placed = false;
    const auto r = rig.Run(*clip, 10.0, [&](double now) {
        if (!placed && now >= 4.5) {
            // The buffer's reach has moved past 2 s: only the clip's hold keeps that marker.
            place(4.5, "During", 4.5);
            place(5.5, "After", 4.5);
            placed = true;
        }
    });
    REQUIRE(placed);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    const ProbeInfo info = Probe(r.path);
    REQUIRE_MESSAGE(info.ok, info.error);
    REQUIRE(info.chapters.size() == 3);
    CHECK(info.chapters[0].title == kStartChapter);
    CHECK(info.chapters[1].title == "Before");
    CHECK(info.chapters[1].start_s == doctest::Approx(1.0).epsilon(0.002));
    CHECK(info.chapters[2].title == "During");
    CHECK(info.chapters[2].start_s == doctest::Approx(3.5).epsilon(0.002));
    REQUIRE(info.format_tags.count("markers") == 1);
    CHECK(info.format_tags.at("markers").find("After") == std::string::npos);
    clip->Close();
    // The hold went with the clip: the next Add prunes what the buffer no longer reaches.
    place(9.0, "Later", 5.0);
    CHECK(timeline.Size() == 2);  // "After" and "Later"
}

TEST_CASE("clip: Extend moves the end out while the clip records") {
    ClipRig rig(L"extend");
    rig.FeedTo(180);
    rig.now_s = 3.0;
    auto clip = rig.Open(3.0, 1.0, 1.0);
    REQUIRE(clip);
    bool extended = false;
    const auto r = rig.Run(*clip, 10.0, [&](double now) {
        if (!extended && now >= 3.5) {
            CHECK(clip->Extend(rig.At(6.0)));
            CHECK(clip->Extend(rig.At(5.0)));  // an earlier end never shortens it
            extended = true;
        }
    });
    CHECK(extended);
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(ProbeVideoFrames(r.path).count == 240);  // 2 s .. 6 s
}

TEST_CASE("clip: however often it's extended, a clip ends kClipMaxAfterSeconds past its event") {
    ClipRig rig(L"cap", 4u << 20, 2u << 20);  // the long tail fits only because it releases behind itself
    rig.FeedTo(120);
    rig.now_s = 2.0;
    auto clip = rig.Open(2.0, 1.0, 1000.0);
    REQUIRE(clip);
    CHECK_FALSE(clip->Extend(rig.At(5000.0)));  // past the cap: the caller opens a new clip instead
    CHECK(clip->Extend(rig.At(2.0 + kClipMaxAfterSeconds)));
    const auto r = rig.Run(*clip, 1000.0);
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.end == ClipEnd::kReached);
    CHECK(r.seconds == doctest::Approx(1.0 + kClipMaxAfterSeconds));
    CHECK(rig.ring.LiveBytes() <= (6u << 20));
}

TEST_CASE("clip: a held clip runs past its end and is cut back to it when released") {
    // The same window with and without a hold: 2 s .. 5.03 s, which ends inside a GOP.
    ClipRequest req;
    std::vector<uint64_t> frames;
    std::vector<double>   audio;
    for (const bool hold : {false, true}) {
        CAPTURE(hold);
        ClipRig rig(hold ? L"held" : L"held-not");
        rig.AddAudio(20.0);
        MarkerTimeline timeline;
        rig.ctx.markers = &timeline;
        for (const double at : {4.0, 6.0}) {
            Marker m;
            m.qpc   = rig.At(at);
            m.label = at < 5 ? "inside" : "cut off";
            REQUIRE(timeline.Add(m, "", 0) == MarkerTimeline::AddResult::kAdded);
        }
        rig.FeedTo(180);
        rig.now_s = 3.0;
        req.event_qpc      = rig.At(3.0);
        req.before_seconds = 1.0;
        req.after_seconds  = 2.03;
        req.hold           = hold;
        auto clip = ClipSession::Open(&rig.ctx, req, nullptr, nullptr);
        REQUIRE(clip);
        double     last = 0;
        const auto r = rig.Run(*clip, 60.0, [&](double now) {
            last = now;
            if (now >= 9.0) clip->Release();
        });
        CHECK((last >= 9.0) == hold);
        CHECK(r.outcome == SaveOutcome::kSaved);
        CHECK(r.end == ClipEnd::kReached);
        CHECK(r.seconds == doctest::Approx(3.03).epsilon(0.01));
        CHECK(DecodeErrors(r.path).empty());
        const auto probe = Probe(r.path);
        std::string chapters;
        for (const auto& c : probe.chapters) chapters += c.title + "|";
        CHECK(chapters.find("inside") != std::string::npos);
        CHECK(chapters.find("cut off") == std::string::npos);
        frames.push_back(ProbeVideoFrames(r.path).count);
        audio.push_back(static_cast<double>(DecodeAudio(r.path, 0).samples.size()));
    }
    CHECK(frames[0] == frames[1]);
    CHECK(audio[0] == audio[1]);
}

TEST_CASE("clip: a crash while a clip is open leaves a file the next start makes plain") {
    ClipRig rig(L"crash");
    rig.AddAudio(20.0);
    rig.KeepRecords();
    MarkerTimeline timeline;
    rig.ctx.markers       = &timeline;
    rig.ctx.monitor_label = L"Main";
    Marker m;
    m.qpc   = rig.At(4.0);
    m.label = "Kill";
    REQUIRE(timeline.Add(m, "tool", 0) == MarkerTimeline::AddResult::kAdded);
    rig.FeedTo(180);
    rig.now_s = 3.0;
    ClipRequest req;
    req.event_qpc      = rig.At(3.0);
    req.before_seconds = 2.0;
    req.after_seconds  = 2.0;
    req.app            = "Tool";
    req.marker_app     = "tool";
    req.id             = 7;
    req.title          = L"3K";
    req.hold           = true;
    auto clip = ClipSession::Open(&rig.ctx, req, nullptr, nullptr);
    REQUIRE(clip);
    CHECK(rig.Records().empty());  // no file yet
    const std::wstring         copy = TestOutputPath(L"clip\\crash-copy.mp4");
    std::vector<LeftRecording> left;
    const auto r = rig.Run(*clip, 60.0, [&](double now) {
        if (now < 8.0) return;
        if (left.empty()) {  // what a crash here would leave
            left = rig.Records();
            std::filesystem::copy_file(rig.ctx.out_path, copy, std::filesystem::copy_options::overwrite_existing);
        }
        clip->Release();
    });
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.seconds == doctest::Approx(4.0));
    CHECK(rig.Records().empty());

    REQUIRE(left.size() == 1);
    OpenRecordingInfo info = left[0].info;
    CHECK(info.clip);
    CHECK(info.path == r.path);
    CHECK(info.file_id == FileIdAt(r.path));
    CHECK(info.app == "Tool");
    CHECK(info.owner == "tool");
    CHECK(info.recording.ends_with("-7"));
    CHECK(info.monitor == "Main");
    CHECK(info.title == "3K");
    const Mp4FragmentedWriter::Recovered recovered = Mp4FragmentedWriter::Recover(copy, info.markers);
    REQUIRE_MESSAGE(recovered.result == Mp4FragmentedWriter::Recovery::kRecovered, recovered.detail);
    // From 1 s to the last whole fragment before 8 s: past the clip's end, which only the engine knew.
    CHECK(recovered.video_ms >= 5000);
    CHECK(recovered.video_ms <= 7000);
    CHECK(DecodeErrors(copy).empty());
    const double seconds = static_cast<double>(recovered.video_ms) / 1000.0;
    const Pcm    pcm     = DecodeAudio(copy, 0);
    CHECK(pcm.Seconds() > seconds - 2.5);  // drained a second at a time, written with the next fragment
    CHECK(ToneAmplitude(pcm, 440.0, kRate, kRate / 2) == doctest::Approx(0.5).epsilon(0.06));
    std::string chapters;
    for (const auto& c : Probe(copy).chapters) chapters += c.title + "|";
    CHECK(chapters.find("Kill") != std::string::npos);
}

TEST_CASE("clip: a write that fails costs a held clip only what it had past its end") {
    for (const bool past_end : {true, false}) {
        CAPTURE(past_end);
        ClipRig rig(past_end ? L"full-past" : L"full-before");
        rig.AddAudio(20.0);
        rig.KeepRecords();
        rig.FeedTo(180);
        rig.now_s = 3.0;
        ClipRequest req;
        req.event_qpc      = rig.At(3.0);
        req.before_seconds = 1.0;
        req.title          = L"3K";
        req.after_seconds  = past_end ? 3.7 : 20.0;  // to 6.7 s, or on past the failure
        req.hold           = true;
        auto clip = ClipSession::Open(&rig.ctx, req, nullptr, nullptr);
        REQUIRE(clip);
        // Past the end the full disk still has less than a fragment: the room a failed one gives back,
        // for the last audio and the moov.
        std::optional<FullDisk> full;
        const auto r = rig.Run(*clip, 60.0, [&](double now) {
            if (now < 7.0 || full) return;
            const auto written = LookAtFile(rig.ctx.out_path);
            REQUIRE(written);
            const uint64_t fragment = written->bytes / 5;  // five seconds of footage so far
            full.emplace(rig.ctx.out_path, written->bytes + (past_end ? fragment * 3 / 4 : 0));
            REQUIRE(full->ok());
        });
        REQUIRE(full);
        full.reset();
        CHECK(rig.now_s < 10.0);  // it ended there
        if (past_end) {  // by 0.3 s: the audio up to the end isn't on the disk yet
            CHECK(r.outcome == SaveOutcome::kSaved);
            CHECK(r.end == ClipEnd::kReached);
            CHECK(ProbeVideoFrames(r.path).count == 282);  // 2 s .. 6.7 s
            CHECK(DecodeAudio(r.path, 0).Seconds() == doctest::Approx(4.7).epsilon(0.01));
            CHECK(rig.Records().empty());
            continue;
        }
        CHECK(r.outcome == SaveOutcome::kFailed);
        const auto left = rig.Records();
        REQUIRE(left.size() == 1);
        const auto done = RecoverLeftRecordings(left);
        REQUIRE(done.size() == 1);
        CHECK(done[0].clip);
        CHECK(done[0].title == NarrowUtf8(req.title));
        CHECK(done[0].path == r.path);
        CHECK(done[0].seconds > 3.0);
        CHECK(DecodeErrors(r.path).empty());
        CHECK(rig.Records().empty());
    }
}

TEST_CASE("clip: a request during a hold extends a clip already past its end") {
    ClipRig rig(L"held-extend");
    rig.FeedTo(180);
    rig.now_s = 3.0;
    ClipRequest req;
    req.event_qpc      = rig.At(3.0);
    req.before_seconds = 1.0;
    req.after_seconds  = 1.0;
    req.hold           = true;
    auto clip = ClipSession::Open(&rig.ctx, req, nullptr, nullptr);
    REQUIRE(clip);
    bool extended = false;
    const auto r = rig.Run(*clip, 60.0, [&](double now) {
        if (!extended && now >= 8.0) {
            CHECK(clip->Extend(rig.At(10.0)));
            clip->Release();  // before the new end: it still runs to it
            extended = true;
        }
    });
    CHECK(extended);
    CHECK(r.end == ClipEnd::kReached);
    CHECK(ProbeVideoFrames(r.path).count == 480);  // 2 s .. 10 s, nothing missing between
    CHECK(DecodeErrors(r.path).empty());
}

TEST_CASE("clip: a hold ends by itself, and whatever ends it keeps only what was asked for") {
    const auto run = [](const wchar_t* name, double feed_limit_s, const std::function<void(ClipRig&, ClipSession&, double)>& on_wait,
                        double* ended_at = nullptr) {
        ClipRig rig(name, 4u << 20, 2u << 20);
        rig.FeedTo(180);
        rig.now_s = 3.0;
        ClipRequest req;
        req.event_qpc      = rig.At(3.0);
        req.before_seconds = 1.0;
        req.after_seconds  = 1.0;
        req.hold           = true;
        auto clip = ClipSession::Open(&rig.ctx, req, nullptr, nullptr);
        REQUIRE(clip);
        const auto r = rig.Run(*clip, feed_limit_s, [&](double now) { if (on_wait) on_wait(rig, *clip, now); });
        if (ended_at) *ended_at = rig.now_s;
        CHECK(r.outcome == SaveOutcome::kSaved);
        CHECK(r.end == ClipEnd::kReached);
        CHECK(ProbeVideoFrames(r.path).count == 120);  // 2 s .. 4 s
        CHECK(DecodeErrors(r.path).empty());
    };
    double ended_at = 0;
    run(L"held-limit", 1000.0, {}, &ended_at);
    CHECK(ended_at == doctest::Approx(3.0 + kClipMaxHoldSeconds).epsilon(0.01));
    run(L"held-stall", 6.0, {}, &ended_at);
    CHECK(ended_at < 10.0);
    run(L"held-stop", 60.0, [](ClipRig&, ClipSession& clip, double now) { if (now >= 7.0) clip.Stop(); });
    bool cut = false;
    run(L"held-barrier", 60.0, [&](ClipRig& rig, ClipSession&, double now) {
        if (!cut && now >= 7.0) { rig.ring.Barrier(rig.Tick(rig.fed)); cut = true; }
    });
}

TEST_CASE("clip: holding a clip opened without a hold moves its limit out") {
    ClipRig rig(L"held-cap");
    rig.FeedTo(120);
    rig.now_s = 2.0;
    auto clip = rig.Open(2.0, 1.0, 1.0);
    REQUIRE(clip);
    CHECK_FALSE(clip->Extend(rig.At(2.0 + kClipMaxHoldSeconds)));
    CHECK_FALSE(clip->Extend(rig.At(3.0 + kClipMaxHoldSeconds), false, true));
    CHECK(clip->Extend(rig.At(2.0 + kClipMaxHoldSeconds), false, true));
}

TEST_CASE("clip: Stop ends the clip with what it took, as a whole file") {
    ClipRig rig(L"stop");
    rig.FeedTo(180);
    rig.now_s = 3.0;
    auto clip = rig.Open(3.0, 2.0, 30.0);
    REQUIRE(clip);
    const auto r = rig.Run(*clip, 60.0, [&](double now) {
        if (now >= 4.0) clip->Stop();
    });
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.end == ClipEnd::kStopped);
    CHECK(r.seconds == doctest::Approx(3.0).epsilon(0.05));
    CHECK(DecodeErrors(r.path).empty());
}

TEST_CASE("clip: a barrier cut while it records ends the file there") {
    ClipRig rig(L"segment");
    rig.FeedTo(180);
    rig.now_s = 3.0;
    auto clip = rig.Open(3.0, 2.0, 10.0);
    REQUIRE(clip);
    uint64_t cut_at = 0;
    const auto r = rig.Run(*clip, 20.0, [&](double now) {
        if (!cut_at && now >= 4.0) {
            cut_at = rig.fed;
            rig.ring.Barrier(rig.Tick(cut_at));  // a resolution change at about 4 s
        }
    });
    REQUIRE(cut_at > 0);
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.end == ClipEnd::kSegmentEnded);
    CHECK(ProbeVideoFrames(r.path).count == static_cast<size_t>(cut_at - 60));  // 1 s .. the cut
}

TEST_CASE("clip: footage that stops arriving ends the clip after the stall time") {
    ClipRig rig(L"stall");
    rig.FeedTo(180);
    rig.now_s = 3.0;
    auto clip = rig.Open(3.0, 2.0, 10.0);
    REQUIRE(clip);
    const auto r = rig.Run(*clip, 3.0);  // nothing past 3 s: capture paused, Instant Replay off
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.end == ClipEnd::kStalled);
    CHECK(rig.now_s == doctest::Approx(3.0 + kClipStallSeconds).epsilon(0.05));
    CHECK(ProbeVideoFrames(r.path).count == 120);
}

TEST_CASE("clip: a writer that falls past the headroom fails its own file, not the ring") {
    ClipRig rig(L"broken", 1u << 20, 128u << 10);
    rig.KeepRecords();
    rig.FeedTo(120);
    rig.now_s = 2.0;
    auto clip = rig.Open(2.0, 0.5, 30.0);
    REQUIRE(clip);
    const auto r = rig.Run(*clip, 200.0, [&](double) { rig.FeedTo(rig.fed + 6000); });  // a stalled disk
    CHECK(r.outcome == SaveOutcome::kFailed);
    CHECK(r.end == ClipEnd::kBroken);
    CHECK_FALSE(LookAtFile(r.path));
    CHECK(rig.Records().empty());
    CHECK(rig.ring.LiveBytes() <= (1u << 20) + (128u << 10));
}

TEST_CASE("clip: the user's hotkey save during an open clip is its own file, neither costs the other") {
    ClipRig rig(L"alongside");
    rig.ctx.save_overlap_policy = "truncate";
    rig.FeedTo(180);
    rig.now_s = 3.0;
    auto clip = rig.Open(3.0, 2.0, 2.0);
    REQUIRE(clip);
    bool saved = false;
    uint64_t fed_at_save = 0;
    const std::wstring hotkey = TestOutputPath(L"clip\\alongside-hotkey.mp4");
    RemoveFile(hotkey);
    const auto r = rig.Run(*clip, 10.0, [&](double now) {
        if (saved || now < 4.0) return;
        const std::wstring clip_path = rig.ctx.out_path;
        rig.ctx.out_path = hotkey;
        rig.ctx.save_in_flight.store(true);
        StdoutSilencer quiet;
        CHECK(DoSave(&rig.ctx, rig.At(now)).outcome == SaveOutcome::kSaved);  // not busy
        rig.ctx.out_path = clip_path;
        fed_at_save = rig.fed;
        saved = true;
    });
    REQUIRE(saved);
    CHECK(ProbeVideoFrames(hotkey).count == static_cast<size_t>(fed_at_save));  // from 0 s up to the press
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(ProbeVideoFrames(r.path).count == 240);  // the truncate cut doesn't touch the clip
}

TEST_CASE("clip: a clip longer than the audio rings' reach keeps its opening audio") {
    ClipRig rig(L"audio");
    rig.AddAudio(0.0);  // the track rings hold only their slack, about 20 s at 192 kbps: the clip runs 42 s
    rig.FeedTo(120);
    rig.now_s = 2.0;
    auto clip = rig.Open(2.0, 2.0, 40.0);
    REQUIRE(clip);
    const auto r = rig.Run(*clip, 60.0);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    CHECK(r.seconds == doctest::Approx(42.0));
    const Pcm pcm = DecodeAudio(r.path, 0);
    CHECK(pcm.Seconds() == doctest::Approx(42.0).epsilon(0.01));
    CHECK(ToneAmplitude(pcm, 440.0, 0, kRate / 2) == doctest::Approx(0.5).epsilon(0.06));
    CHECK(ToneAmplitude(pcm, 440.0, 41 * kRate, kRate / 2) == doctest::Approx(0.5).epsilon(0.06));
}

TEST_CASE("clip: two clips of one moment get their own files, a long title cut to fit") {
    ClipRig rig(L"names");
    rig.ctx.out_path    = L"out\\ombra.mp4";  // the output.filename template, as live
    rig.ctx.output_root = NarrowUtf8(TestOutputPath(L"clip\\names"));
    rig.ctx.output_filename = "{game} {date} {time}.mp4";
    rig.FeedTo(180);
    rig.now_s = 3.0;
    ClipRequest req;
    req.event_qpc      = rig.At(3.0);
    req.before_seconds = 2.0;
    req.after_seconds  = 1.0;
    req.title          = std::wstring(300, L'x');
    SaveOutcome why = SaveOutcome::kFailed;
    auto first  = ClipSession::Open(&rig.ctx, req, nullptr, &why);
    auto second = ClipSession::Open(&rig.ctx, req, nullptr, &why);  // before the first's file exists
    REQUIRE(first);
    REQUIRE(second);
    const auto a = rig.Run(*first, 10.0);
    const auto b = rig.Run(*second, 10.0);
    CHECK(a.outcome == SaveOutcome::kSaved);
    CHECK(b.outcome == SaveOutcome::kSaved);
    CHECK(a.path != b.path);
    CHECK(a.path.find(L".mp4 - ") == std::wstring::npos);  // the title goes before the extension
    CHECK(a.path.find(std::wstring(64, L'x') + L".mp4") != std::wstring::npos);
    CHECK(a.path.find(std::wstring(65, L'x')) == std::wstring::npos);
    CHECK(ProbeVideoFrames(a.path).count == 180);
    CHECK(ProbeVideoFrames(b.path).count == 180);
}

TEST_CASE("clip: on engine exit every monitor's clip ends, is written and reported before the wait returns") {
    ClipRig first(L"exit-a"), second(L"exit-b");
    for (ClipRig* rig : {&first, &second}) {
        rig->ctx.out_path      = L"out\\ombra.mp4";  // templated, under the test's own root
        rig->ctx.output_root   = NarrowUtf8(TestOutputPath(L"clip\\exit"));
        rig->ctx.monitor_label = rig == &first ? L"A" : L"B";
        rig->EndNow(3.0);
        rig->FeedTo(180);
    }
    FakePipeline first_sup, second_sup;
    first.ctx.supervisor      = &first_sup;
    second.ctx.supervisor     = &second_sup;
    second.ctx.monitor_device = "\\\\.\\DISPLAY98";
    std::atomic<int> reported{0};
    ClipRequest req;
    req.event_qpc      = QpcNow();
    req.before_seconds = 2.0;
    req.after_seconds  = 30.0;
    auto group = StartClip({&first.ctx, &second.ctx}, req, [&](const ReplaySaveResults&) { ++reported; });
    REQUIRE(group);
    CHECK(ClipsOpen(&first.ctx));
    // The second display stops recording while the clip is open.
    second_sup.SetOutage(RecordingOutage{std::chrono::steady_clock::now() - std::chrono::seconds(20), false});
    StopClipsAndWait(&first.ctx);
    StopClipsAndWait(&second.ctx);

    CHECK(group->Done().wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    CHECK(reported.load() == 1);
    CHECK_FALSE(ClipsOpen(&first.ctx));
    CHECK_FALSE(ClipsOpen(&second.ctx));
    req.event_qpc = QpcNow();
    CHECK_FALSE(group->Extend(req));
    const ReplaySaveResults results = group->Done().get();
    first.ctx.supervisor = second.ctx.supervisor = nullptr;
    CHECK(results.outcome == SaveOutcome::kSaved);
    CHECK(results.displays_down == DisplaysDown{1, 2, 98, false});
    REQUIRE(results.monitors.size() == 2);
    for (const auto& m : results.monitors) {
        CHECK(m.outcome == SaveOutcome::kSaved);
        CHECK(ProbeVideoFrames(m.path).count >= 120);
        CHECK(DecodeErrors(m.path).empty());
    }
    CHECK(results.monitors[0].path != results.monitors[1].path);
}

TEST_CASE("clip: requests that join a held clip leave one file, from the earliest start, under the latest title") {
    for (const size_t displays : {size_t{1}, size_t{2}}) {
        CAPTURE(displays);
        const std::wstring root = TestOutputPath(displays == 1 ? L"clip\\round" : L"clip\\round-two");
        std::filesystem::remove_all(root);
        ClipRig a(L"round-a"), b(L"round-b");
        std::vector<SaveContext*> contexts;
        const int64_t now = QpcNow();
        for (ClipRig* rig : {&a, &b}) {
            rig->ctx.out_path      = L"out\\ombra.mp4";
            rig->ctx.output_root   = NarrowUtf8(root);
            rig->ctx.monitor_label = rig == &a ? L"A" : L"B";
            rig->EndNow(8.0);
            rig->FeedTo(480);
            rig->KeepRecords();
            if (contexts.size() < displays) contexts.push_back(&rig->ctx);
        }
        const auto request = [&](double event_ago, double before, const wchar_t* title, bool hold, uint64_t holder) {
            ClipRequest req;
            req.event_qpc      = now - static_cast<int64_t>(event_ago * static_cast<double>(QpcFrequency()));
            req.before_seconds = before;
            req.after_seconds  = 0.5;
            req.title          = title;
            req.hold           = hold;
            req.holder         = holder;
            return req;
        };
        AppClips clips;
        int      done = 0;
        const StartClipFeedback feedback = [&](int64_t, const ClipRequest&) {
            return ClipFeedback{[&](const ReplaySaveResults&) { ++done; }, {}};
        };
        // 4 s in, reaching back to 3 s; then one that reaches back to the start; then an untitled one.
        const auto first = clips.Request("tool", contexts, request(4.0, 1.0, L"3K", true, 7), feedback);
        const auto second = clips.Request("tool", contexts, request(3.0, 5.0, L"4K", true, 8), feedback);
        const auto third = clips.Request("tool", contexts, request(2.0, 1.0, L"", false, 0), feedback);
        REQUIRE((first && second && third));
        CHECK(second->extended);
        CHECK(third->extended);
        CHECK(third->id == first->id);
        CHECK_FALSE(clips.Release(9));
        CHECK_FALSE(clips.Holds(9));
        CHECK(clips.Holds(7));
        CHECK(clips.Release(7));
        CHECK_FALSE(clips.Holds(7));
        CHECK_FALSE(clips.Release(7));
        CHECK(first->done.wait_for(std::chrono::milliseconds(300)) == std::future_status::timeout);  // 8 holds it yet
        CHECK(clips.Release(8));
        REQUIRE(first->done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);  // well before a stall ends it
        const ReplaySaveResults r = first->done.get();
        for (SaveContext* ctx : contexts) StopClipsAndWait(ctx);
        CHECK(r.outcome == SaveOutcome::kSaved);
        CHECK(done == 1);
        REQUIRE(r.monitors.size() == displays);
        for (const auto& m : r.monitors) {
            CAPTURE(NarrowUtf8(m.path));
            CHECK(m.seconds == doctest::Approx(6.5).epsilon(0.02));
            CHECK(DecodeErrors(m.path).empty());
            const std::filesystem::path path(m.path);
            const std::wstring named = displays == 1 ? path.stem().wstring() : path.parent_path().filename().wstring();
            CHECK(named.ends_with(L" - 4K"));
            CHECK(named.find(L"3K") == std::wstring::npos);
            if (displays == 2) CHECK((path.filename() == L"A.mp4" || path.filename() == L"B.mp4"));
            CHECK(m.paths == std::vector<std::wstring>{m.path});
        }
        size_t files = 0;
        for (const auto& e : std::filesystem::recursive_directory_iterator(root)) files += e.is_regular_file();
        CHECK(files == displays);  // the clip the earlier one replaced is gone
        CHECK((a.Records().empty() && b.Records().empty()));
    }
}

TEST_CASE("clip: a clip takes its new title's first free name, and keeps its own when it can't be renamed") {
    const std::filesystem::path dir = TestOutputPath(L"clip\\retitle");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto make = [&](const std::filesystem::path& name) {
        std::ofstream(dir / name) << std::string(name.filename().wstring().size(), 'x');
        return (dir / name).wstring();
    };
    const auto names = [](const std::vector<std::wstring>& paths) { return std::filesystem::path(paths.at(0)).filename().wstring(); };
    const auto kept = std::filesystem::file_size(make(L"Game 1 - 4K.mp4"));
    std::vector<std::wstring> paths{make(L"Game 1 - 3K_001.mp4")};
    RetitleClips(paths, false, L"3K", L"4K");
    CHECK(names(paths) == L"Game 1 - 4K_001.mp4");
    CHECK(std::filesystem::exists(paths[0]));
    CHECK(std::filesystem::file_size(dir / L"Game 1 - 4K.mp4") == kept);  // not overwritten

    paths = {make(L"Game 2.mp4")};
    RetitleClips(paths, false, L"", L"Ace: yes?");
    CHECK(names(paths).starts_with(L"Game 2 - Ace"));
    const std::vector<std::wstring> same = paths;
    RetitleClips(paths, false, L"Ace: yes?", L"");
    CHECK(paths == same);

    paths = {make(L"Game 3 - 3K.mp4")};
    {
        const DiskFile open(paths[0], DiskFile::Mode::kUpdate);
        REQUIRE(open.IsOpen());
        RetitleClips(paths, false, L"3K", L"4K");
    }
    CHECK(names(paths) == L"Game 3 - 3K.mp4");
    CHECK(std::filesystem::exists(paths[0]));
    RetitleClips(paths, false, L"3K", L"3k");  // only the case: the name isn't taken by another
    CHECK(names(paths) == L"Game 3 - 3k.mp4");

    // One folder for two displays, which a hotkey save of the same second writes into as well.
    const std::filesystem::path shared = L"Game 4", titled = dir / L"Game 4 - 4K";
    std::filesystem::create_directories(dir / shared);
    const std::wstring hotkey = make(shared / L"C.mp4");
    paths = {make(shared / L"A.mp4"), make(shared / L"B.mp4")};
    RetitleClips(paths, true, L"", L"4K");
    CHECK(paths == std::vector<std::wstring>{(titled / L"A.mp4").wstring(), (titled / L"B.mp4").wstring()});
    CHECK((std::filesystem::exists(paths[0]) && std::filesystem::exists(paths[1])));
    CHECK(std::filesystem::exists(hotkey));

    // One of the two is open elsewhere: both stay.
    const std::vector<std::wstring> both = paths;
    {
        const DiskFile second(paths[1], DiskFile::Mode::kUpdate);
        REQUIRE(second.IsOpen());
        RetitleClips(paths, true, L"4K", L"Ace");
    }
    CHECK(paths == both);
    CHECK((std::filesystem::exists(paths[0]) && std::filesystem::exists(paths[1])));
    CHECK_FALSE(std::filesystem::exists(dir / L"Game 4 - Ace"));
    RetitleClips(paths, true, L"4K", L"Ace");  // the last ones out take the folder with them
    CHECK((std::filesystem::exists(paths[0]) && !std::filesystem::exists(dir / L"Game 4 - 4K")));
}

TEST_CASE("clip: a default start never moves an open clip's, and a fixed file name isn't written twice") {
    for (const bool fixed : {false, true}) {
        CAPTURE(fixed);
        const std::wstring root = TestOutputPath(L"clip\\default-start");
        std::filesystem::remove_all(root);
        ClipRig rig(L"default-start");
        if (!fixed) {
            rig.ctx.out_path    = L"out\\ombra.mp4";
            rig.ctx.output_root = NarrowUtf8(root);
        }
        rig.EndNow(8.0);
        rig.FeedTo(480);
        ClipRequest req;
        req.event_qpc      = QpcNow() - 4 * QpcFrequency();
        req.before_seconds = 1.0;
        req.after_seconds  = 0.5;
        req.hold           = true;
        req.holder         = 1;
        AppClips clips;
        const auto first = clips.Request("tool", {&rig.ctx}, req);
        req.before_seconds = 30.0;
        req.before_given   = fixed;
        const auto second = clips.Request("tool", {&rig.ctx}, req);
        REQUIRE((first && second));
        CHECK(second->extended);
        CHECK(clips.Release(1));
        REQUIRE(first->done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        const ReplaySaveResults r = first->done.get();
        StopClipsAndWait(&rig.ctx);
        CHECK(r.outcome == SaveOutcome::kSaved);
        CHECK(r.monitors.at(0).seconds < 3.0);
    }
}

TEST_CASE("clip: an app's request during its own open clip extends it; another app's opens its own") {
    EventHub events;  // before the rig: its clips publish into it
    Subscription heard(events, false), own(events, true);
    heard.Set({"clip_saved"});
    own.Set({"clip_saved"});
    ClipRig rig(L"apps");
    rig.ctx.events      = &events;
    rig.ctx.out_path    = L"out\\ombra.mp4";  // templated, so two clips get two names
    rig.ctx.output_root = NarrowUtf8(TestOutputPath(L"clip\\apps"));
    MarkerTimeline timeline;
    rig.ctx.markers = &timeline;
    rig.EndNow(3.0);
    rig.FeedTo(180);
    ClipRequest req;
    req.event_qpc      = QpcNow();
    // Each app's marker goes only into its own clip.
    for (const char* app : {"tool", "other"}) {
        Marker m;
        m.qpc   = req.event_qpc - QpcFrequency();
        m.label = std::string(app) + " mark";
        m.owner = app;
        REQUIRE(timeline.Add(m, app, 0) == MarkerTimeline::AddResult::kAdded);
    }
    req.before_seconds = 2.0;
    req.after_seconds  = 30.0;
    AppClips clips;
    int feedbacks = 0;
    std::vector<std::pair<int64_t, std::string>> started, extensions;
    const StartClipFeedback feedback = [&](int64_t until, const ClipRequest& by) {
        ++feedbacks;
        started.emplace_back(until, by.app);
        ClipFeedback made;
        made.extended = [&](int64_t new_until, const ClipRequest& joined) { extensions.emplace_back(new_until, joined.app); };
        return made;
    };
    const auto after = static_cast<int64_t>(std::llround(req.after_seconds * static_cast<double>(QpcFrequency())));
    req.app = "tool";  // the name an event and toast show; the first argument is the clip's key
    const auto first = clips.Request("tool", {&rig.ctx}, req, feedback);
    REQUIRE(first);
    CHECK_FALSE(first->extended);
    REQUIRE(started.size() == 1);
    CHECK(started[0] == std::make_pair(req.event_qpc + after, std::string("tool")));
    req.event_qpc += QpcFrequency();
    req.app = "tool as";  // another --as name joining the same clip: its toast names it too
    const auto again = clips.Request("tool", {&rig.ctx}, req, feedback);
    REQUIRE(again);
    CHECK(again->extended);
    CHECK(again->id == first->id);
    REQUIRE(extensions.size() == 1);
    CHECK(extensions[0] == std::make_pair(req.event_qpc + after, std::string("tool as")));
    req.app = "other";
    const auto other = clips.Request("other", {&rig.ctx}, req, feedback);
    REQUIRE(other);
    CHECK_FALSE(other->extended);
    CHECK(other->id != first->id);
    CHECK(feedbacks == 2);  // made per new clip, not per extension

    clips.Close();
    CHECK_FALSE(clips.Request("tool", {&rig.ctx}, req, feedback));
    StopClipsAndWait(&rig.ctx);
    const ReplaySaveResults a = first->done.get();
    const ReplaySaveResults b = other->done.get();
    CHECK(again->done.get().monitors.at(0).path == a.monitors.at(0).path);  // one file per combo
    REQUIRE(a.outcome == SaveOutcome::kSaved);
    REQUIRE(b.outcome == SaveOutcome::kSaved);
    CHECK(a.monitors.at(0).path != b.monitors.at(0).path);
    CHECK(ProbeVideoFrames(a.monitors.at(0).path).count >= 120);
    const auto marks = [](const std::wstring& path) {
        std::string out;
        for (const auto& c : Probe(path).chapters)
            if (c.title.find(" mark") != std::string::npos) out += c.title.substr(0, c.title.find(" mark"));
        return out;
    };
    CHECK(marks(a.monitors.at(0).path) == "tool");
    CHECK(marks(b.monitors.at(0).path) == "other");

    // One clip_saved per file, naming its app and id; only Ombra's own client hears the path.
    std::vector<std::string> lines, own_lines;
    REQUIRE(heard.Take(lines));
    REQUIRE(own.Take(own_lines));
    REQUIRE(lines.size() == 2);
    REQUIRE(own_lines.size() == 2);
    for (size_t i = 0; i < 2; ++i) {
        const JsonValue ev = ParseJson(lines[i]), mine = ParseJson(own_lines[i]);
        const JsonValue* app = ev.Find("app");
        const JsonValue* clip = ev.Find("clip");
        REQUIRE((app && clip));
        const bool tool = app->str == "tool";
        CHECK(clip->num == static_cast<double>(tool ? first->id : other->id));
        CHECK(ev.Find("seconds")->num >= 1.0);
        CHECK_FALSE(ev.Find("paths"));
        const JsonValue* paths = mine.Find("paths");
        REQUIRE(paths);
        REQUIRE(paths->arr.size() == 1);
        CHECK(paths->arr[0].str == NarrowUtf8((tool ? a : b).monitors.at(0).path));
    }
}

TEST_CASE("clip: a clip an app asked for starts the saved-clip add-ons, unless such a run asked") {
    ClipRig rig(L"on-saved");
    rig.ctx.out_path    = L"out\\ombra.mp4";
    rig.ctx.output_root = NarrowUtf8(TestOutputPath(L"clip\\on-saved"));
    std::mutex                mutex;
    std::vector<std::wstring> told;
    rig.ctx.on_clip_saved = [&](const std::vector<std::wstring>& files) {  // with no event hub at all
        std::lock_guard<std::mutex> lock(mutex);
        told.insert(told.end(), files.begin(), files.end());
    };
    rig.EndNow(3.0);
    rig.FeedTo(180);
    AppClips    clips;
    ClipRequest req;
    req.event_qpc      = QpcNow();
    req.before_seconds = 2.0;
    req.app            = "tool";
    std::optional<bool> joined_by_run;  // a second request that extends the clip
    SUBCASE("an app") {}
    SUBCASE("a saved clip's run") { req.from_saved_run = true; }
    SUBCASE("a saved clip's run, then the app itself") {
        req.from_saved_run = true;
        joined_by_run      = false;
    }
    SUBCASE("a saved clip's run, twice") {
        req.from_saved_run = true;
        joined_by_run      = true;
    }
    SUBCASE("an app, then a saved clip's run") { joined_by_run = true; }
    if (joined_by_run) req.after_seconds = 30.0;
    const auto clip = clips.Request("tool", {&rig.ctx}, req);
    REQUIRE(clip);
    const bool only_runs = req.from_saved_run && joined_by_run.value_or(true);
    if (joined_by_run) {
        req.from_saved_run = *joined_by_run;
        const auto again = clips.Request("tool", {&rig.ctx}, req);
        REQUIRE(again);
        REQUIRE(again->extended);
    }
    clips.Close();
    StopClipsAndWait(&rig.ctx);
    const ReplaySaveResults r = clip->done.get();
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    std::lock_guard<std::mutex> lock(mutex);
    if (only_runs) CHECK(told.empty());
    else CHECK(told == std::vector<std::wstring>{r.monitors.at(0).path});
}

TEST_CASE("clip: an app's request after its clip was refused or ended opens a new one") {
    ClipRig rig(L"apps-ended");
    rig.ctx.out_path    = L"out\\ombra.mp4";
    rig.ctx.output_root = NarrowUtf8(TestOutputPath(L"clip\\apps-ended"));
    AppClips clips;
    ClipRequest req;
    req.event_qpc      = QpcNow();
    req.before_seconds = 2.0;
    const auto refused = clips.Request("tool", {&rig.ctx}, req);  // no footage: refused at once
    REQUIRE(refused);
    CHECK(refused->done.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    CHECK(refused->done.get().outcome == SaveOutcome::kNothingNew);

    rig.EndNow(3.0);
    rig.FeedTo(180);
    req.event_qpc = QpcNow();
    const auto ended = clips.Request("tool", {&rig.ctx}, req);  // after 0: ends at the event
    REQUIRE(ended);
    CHECK(ended->id != refused->id);
    REQUIRE(ended->done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(ended->done.get().outcome == SaveOutcome::kSaved);
    const auto next = clips.Request("tool", {&rig.ctx}, req);  // the finished clip isn't extended
    REQUIRE(next);
    CHECK_FALSE(next->extended);
    CHECK(next->id != ended->id);
    REQUIRE(next->done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(next->done.get().monitors.at(0).path != ended->done.get().monitors.at(0).path);
}

TEST_CASE("clip: with no footage in reach a clip doesn't open") {
    ClipRig rig(L"empty");
    SaveOutcome why = SaveOutcome::kSaved;
    CHECK_FALSE(rig.Open(3.0, 2.0, 2.0, &why));
    CHECK(why == SaveOutcome::kNothingNew);
    CHECK_FALSE(ClipsOpen(&rig.ctx));
}

TEST_CASE("clip: with recording down, footage that ends before the clip begins isn't given as one") {
    ClipRig rig(L"outage");
    FakePipeline supervisor;
    rig.ctx.supervisor = &supervisor;
    rig.FeedTo(180);  // 0..3 s
    CHECK(rig.Open(3.0, 0.0, 2.0));  // live: the next frame is on its way
    supervisor.SetOutage(RecordingOutage{std::chrono::steady_clock::now(), true});
    SaveOutcome why = SaveOutcome::kSaved;
    CHECK_FALSE(rig.Open(40.0, 5.0, 2.0, &why));
    CHECK(why == SaveOutcome::kNothingNew);
    CHECK_FALSE(ClipsOpen(&rig.ctx));
    CHECK(rig.Open(5.0, 4.0, 0.0));  // reaches the footage from before
    rig.ctx.supervisor = nullptr;
}

}  // namespace ombra::test
