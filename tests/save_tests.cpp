// The save path end to end without a GPU: a real H.264 stream and synthetic tones go through the
// engine's own Ring/AudioTrackHub/DoSave, and ffprobe/ffmpeg judge the file.
//
// Not covered here: anything about the encoder's SPS (VUI, profile), which needs real NVENC output.

#include <doctest/doctest.h>

#include "support/audio_analysis.h"
#include "support/h264_fixture.h"
#include "support/media_probe.h"
#include "support/process.h"
#include "support/test_env.h"

#include "ombra/audio_tracks.h"
#include "ombra/last_resort.h"
#include "ombra/paths.h"
#include "ombra/reconfig.h"
#include "ombra/ring.h"
#include "ombra/save.h"
#include "ombra/save_toast.h"
#include "ombra/telemetry.h"
#include "ombra/util.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

constexpr uint32_t kRate          = 48000;
constexpr size_t   kPacketFrames  = 480;  // 10 ms, WASAPI's usual loopback period
constexpr double   kToneTolerance = 0.06;

// One engine timeline on the real QPC scale: video tick N and audio frame K both map to QPC from
// the same arbitrary origin, the way the pacer and WASAPI stamp the live rings.
class Timeline {
public:
    Timeline() : freq_(QpcFrequency()), origin_(QpcFrequency() * 1000) {}
    int64_t At(double seconds) const { return origin_ + static_cast<int64_t>(std::llround(seconds * freq_)); }
    int64_t Tick(uint64_t index, uint32_t fps) const {
        return origin_ + static_cast<int64_t>(index) * freq_ / fps;
    }
    int64_t Frame(uint64_t frame) const { return origin_ + static_cast<int64_t>(frame) * freq_ / kRate; }

private:
    int64_t freq_;
    int64_t origin_;
};

struct Tone {
    double freq_hz   = 440.0;
    double amplitude = 0.5;  // of full scale
};

class SaveRig {
public:
    explicit SaveRig(const std::wstring& name, size_t video_capacity = 32u << 20) {
        const H264Fixture& fx = StandardFixture();
        ring.Init(video_capacity, 8u << 20);
        auto params     = std::make_shared<SegmentParams>();
        params->codec_header = fx.sps_pps;
        params->width   = fx.width;
        params->height  = fx.height;
        ring.SetBaseSegmentParams(params);

        ctx.ring                = &ring;
        ctx.fps                 = fx.fps;
        ctx.buffer_seconds      = 3.0;
        ctx.out_path            = TestOutputPath(L"save\\" + name + L".mp4");
        ctx.save_overlap_policy = "overlap";
    }

    // Sources are registered before any audio is fed; the hub is built on first use. Never
    // Start()ed: its background thread runs on real QPC, which would see this synthetic timeline's
    // sources as idle and skip their audio.
    size_t AddSource(const std::string& name, const std::string& group_id, double gain_db = 0.0) {
        REQUIRE(!hub_);
        sources_.push_back({name, group_id, gain_db});
        return sources_.size() - 1;
    }

    AudioTrackHub& Hub() {
        if (!hub_) {
            hub_ = std::make_unique<AudioTrackHub>(timeline.At(0), QpcFrequency(), 192,
                                                   AudioTrackHub::SizeFor(70.0, 192, 0));
            hub_->SetSources(sources_, full_mix);
            ctx.audio = hub_.get();
        }
        return *hub_;
    }

    // Appends ticks [first, first + count), looping the fixture (it's a whole number of GOPs).
    void FeedVideo(uint64_t first, uint64_t count) {
        const H264Fixture& fx = StandardFixture();
        for (uint64_t t = first; t < first + count; ++t) {
            const auto& au = fx.aus[t % fx.aus.size()];
            ring.Append(au.annexb.data(), au.annexb.size(), timeline.Tick(t, fx.fps), t, au.idr);
        }
    }

    // Appends 10 ms packets covering [from_s, to_s). Phase follows the absolute frame index, so
    // separate calls join without a click.
    void FeedTone(size_t source, double from_s, double to_s, Tone tone) {
        const uint64_t first = static_cast<uint64_t>(std::llround(from_s * kRate));
        const uint64_t last  = static_cast<uint64_t>(std::llround(to_s * kRate));
        std::vector<int16_t> packet(kPacketFrames * 2);
        for (uint64_t f = first; f < last; f += kPacketFrames) {
            for (size_t i = 0; i < kPacketFrames; ++i) {
                const double phase = 2.0 * std::numbers::pi * tone.freq_hz * double(f + i) / kRate;
                const auto   s     = static_cast<int16_t>(std::lround(tone.amplitude * 32767.0 * std::sin(phase)));
                packet[i * 2]     = s;
                packet[i * 2 + 1] = s;
            }
            Hub().Append(source, packet.data(), packet.size(), timeline.Frame(f));
        }
    }

    // Starts a segment at `cut_s` whose footage runs from `from_s` at `fps` on its own tick count,
    // as a rebuilt encoder's does. On another GPU its header differs from every earlier one; the
    // level is the byte a decoder doesn't mind.
    enum class Encoder { kAnotherGpu, kSameGpu, kFirstGpu };
    void FeedSegment(BarrierKind kind, double cut_s, double from_s, uint64_t count, uint32_t fps,
                     Encoder encoder = Encoder::kAnotherGpu) {
        const H264Fixture& fx = StandardFixture();
        if (encoder == Encoder::kAnotherGpu) {
            const size_t start = header_[2] == 1 ? 3 : 4;  // the start code; then NAL, profile, constraints, level
            header_[start + 3] = ++level_;
        }
        if (encoder == Encoder::kFirstGpu) header_ = fx.sps_pps;
        auto params          = std::make_shared<SegmentParams>();
        params->codec_header = header_;
        params->width        = fx.width;
        params->height       = fx.height;
        params->fps          = fps;
        ring.Barrier(timeline.At(cut_s), params, kind);
        for (uint64_t t = 0; t < count; ++t) {
            const auto& au = fx.aus[t % fx.aus.size()];
            ring.Append(au.annexb.data(), au.annexb.size(),
                        timeline.At(from_s) + static_cast<int64_t>(t) * QpcFrequency() / fps, t, au.idr);
        }
    }

    ReplaySaveResult SaveFiles(double t_end_s, const std::wstring* group_folder = nullptr) {
        if (!sources_.empty()) Hub();
        ctx.save_in_flight.store(true);
        StdoutSilencer quiet;
        return DoSave(&ctx, timeline.At(t_end_s), group_folder);
    }

    SaveOutcome SaveAt(double t_end_s, const std::wstring* group_folder = nullptr) {
        return SaveFiles(t_end_s, group_folder).outcome;
    }

    bool Save(double t_end_s, const std::wstring* group_folder = nullptr) {
        return SaveAt(t_end_s, group_folder) == SaveOutcome::kSaved;
    }

    std::wstring SavedPath() {
        std::lock_guard<std::mutex> lock(ctx.last_save_mutex);
        return ctx.last_save_path;
    }

    Timeline    timeline;
    Ring        ring;
    SaveContext ctx;
    bool        full_mix = false;  // audio.full_mix_track; set before feeding

private:
    std::vector<uint8_t>           header_ = StandardFixture().sps_pps;  // the newest segment's
    uint8_t                        level_  = 50;
    std::vector<AudioTrackSource>  sources_;
    std::unique_ptr<AudioTrackHub> hub_;
};

size_t FramesAt(double seconds) { return static_cast<size_t>(std::llround(seconds * kRate)); }

// Amplitude of `freq_hz` over a 0.5 s window starting at `from_s` into the decoded track.
double ToneAt(const Pcm& pcm, double freq_hz, double from_s) {
    return ToneAmplitude(pcm, freq_hz, FramesAt(from_s), FramesAt(0.5));
}

double FileSizeMb(const std::wstring& file) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info)) return 0.0;
    return static_cast<double>((static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow) / (1024.0 * 1024.0);
}

void CheckDecodesCleanly(const std::wstring& file) {
    const std::string errors = DecodeErrors(file);
    CHECK_MESSAGE(errors.empty(), "ffmpeg decode errors: " << errors);
}

}  // namespace

TEST_CASE("save: replay fans out with one timestamp, grouped files and one completion") {
    bool fail_second = false;
    SUBCASE("both monitors save") {}
    SUBCASE("one monitor fails") { fail_second = true; }
    SaveRig first(L"replay-first"), second(L"replay-second");
    for (auto* rig : {&first, &second}) {
        rig->ctx.out_path = L"out\\ombra.mp4";
        rig->ctx.output_root = NarrowUtf8(TestOutputPath(L"save\\replay-group"));
        const auto& fx = StandardFixture();
        const int64_t start = QpcNow() - 2 * QpcFrequency();
        for (uint64_t t = 0; t < 2 * fx.fps; ++t) {
            const auto& au = fx.aus[t % fx.aus.size()];
            rig->ring.Append(au.annexb.data(), au.annexb.size(), start + t * QpcFrequency() / fx.fps, t, au.idr);
        }
    }
    first.ctx.monitor_label = L"first";
    second.ctx.monitor_label = L"second";
    if (fail_second) {
        const auto blocker = TestOutputPath(L"replay-blocker");
        std::ofstream file(blocker);
        file << "this is a file, not a directory";
        file.close();
        second.ctx.out_path = blocker + L"\\clip.mp4";
    }
    int starts = 0, finishes = 0;
    std::vector<std::wstring> told;  // for the add-ons that run on saved clips
    first.ctx.on_clip_saved = [&](const std::vector<std::wstring>& files) { told = files; };
    SaveOutcome feedback = SaveOutcome::kFailed;
    const auto result = SaveReplay({&first.ctx, &second.ctx}, [&]() -> SaveFeedback {
        ++starts;
        // Claims must precede feedback and every worker.
        CHECK(first.ctx.save_in_flight.load());
        CHECK(second.ctx.save_in_flight.load());
        return [&](const ReplaySaveResults& r) {
            ++finishes;
            feedback = r.outcome;
            for (auto* rig : {&first, &second}) {
                CHECK_FALSE(rig->ctx.save_in_flight.load());  // written: the next save may start
                CHECK(rig->ctx.saves_finishing.load() == 1);  // but exit still waits for this one
            }
        };
    }).get();
    CHECK(starts == 1);
    CHECK(finishes == 1);
    CHECK(feedback == (fail_second ? SaveOutcome::kFailed : SaveOutcome::kSaved));
    REQUIRE(result.outcome == feedback);
    REQUIRE(result.monitors.size() == 2);
    CHECK(result.monitors[0].outcome == SaveOutcome::kSaved);
    CHECK(result.monitors[0].seconds == doctest::Approx(2.0));  // the clip, not the 3 s buffer
    const auto& a = result.monitors[0].path;
    const auto& b = result.monitors[1].path;
    CheckDecodesCleanly(a);
    CHECK(told == (fail_second ? std::vector<std::wstring>{a} : std::vector<std::wstring>{a, b}));
    if (fail_second) {
        CHECK(result.monitors[1].outcome == SaveOutcome::kFailed);
        CHECK(b.empty());
    } else {
        CHECK(first.ctx.last_save_qpc == second.ctx.last_save_qpc);
        CHECK(a.substr(0, a.find_last_of(L'\\')) == b.substr(0, b.find_last_of(L'\\')));
        CHECK(a != b);
        CheckDecodesCleanly(b);
    }
    CHECK_FALSE(first.ctx.save_in_flight.load());
    CHECK_FALSE(second.ctx.save_in_flight.load());
    CHECK(first.ctx.saves_finishing.load() == 0);
    CHECK(second.ctx.saves_finishing.load() == 0);
}

TEST_CASE("save: the toast's detail names the clip's real length and its game") {
    const auto detail = [](SaveToastInfo info) { return SavedToastText(info).detail; };
    CHECK(detail({1, 29.98f}) == L"Last 30 s");
    CHECK(detail({1, 4.2f}) == L"Last 4 s");
    CHECK(detail({1, 0.6f}) == L"Last 1 s");
    CHECK(detail({1, 120.0f}) == L"Last 2 min");
    CHECK(detail({1, 90.0f}) == L"Last 1 min 30 s");
    CHECK(detail({1, 0.0f}).empty());  // length unknown

    SaveToastInfo info{2, 30.0f};
    SetToastGame(info, L"VALORANT");
    const ToastText t = SavedToastText(info);
    CHECK(t.title == L"2 clips saved");
    CHECK(t.detail == L"Last 30 s · VALORANT");
    CHECK(t.stat == L"30 s");  // a pill's chip
    CHECK(SavedToastText({1, 0.0f}).title == L"Clip saved");

    // A display that wasn't recording takes the line; the length stays the pill's chip.
    info.displays_down = {1, 2, 2, false};
    CHECK(SavedToastText(info).detail == L"Display 2 wasn't recording");
    CHECK(SavedToastText(info).stat == L"30 s");
    info.displays_down = {1, 2, 1, true};
    CHECK(SavedToastText(info).detail == L"Your main display wasn't recording");
    info.displays_down = {2, 3, 0, false};
    CHECK(SavedToastText(info).detail == L"2 of 3 displays weren't recording");
    info.displays_down = {};

    info.held = true;  // a held clip may have ended minutes before its result
    CHECK(SavedToastText(info).detail == L"30 s · VALORANT");
    info.held = false;

    SetToastGame(info, L"");
    CHECK(ToastGame(info).empty());  // off a game: the length alone
    CHECK(SavedToastText(info).detail == L"Last 30 s");
}

TEST_CASE("save: a held clip's toast leads with the clip's title") {
    CHECK(HeldClipText(L"3K").title == L"Clipping 3K");
    CHECK(HeldClipText(L"3K").detail == L"Saves by itself");
    CHECK(HeldClipText(L"").title == L"Clip saves by itself");
    SaveToastInfo info;
    SetToastTitle(info, L"3K\r\n on\tMirage");
    CHECK(ToastTitle(info) == L"3K onMirage");
    SetToastTitle(info, std::wstring(kToastAppUnits - 1, L'a') + L"\xD83D\xDE00");
    CHECK(ToastTitle(info) == std::wstring(kToastAppUnits - 1, L'a'));  // never half an emoji
    SetToastTitle(info, L"");
    CHECK(ToastTitle(info).empty());
}

TEST_CASE("save: an app's toast always names the app, the detail only while the line is on") {
    CHECK(AppToastDetail(L"", L"Last 30 s", true) == L"Last 30 s");
    CHECK(AppToastDetail(L"Command line", L"Last 30 s", true) == L"Command line · Last 30 s");
    CHECK(AppToastDetail(L"Command line", L"Last 30 s", false) == L"Command line");
    CHECK(AppToastDetail(L"", L"Last 30 s", false).empty());
}

TEST_CASE("save: a recording's toast names its length, in hours past one") {
    // A last-resort folder crosses the mapping, and the card names it.
    SaveToastInfo elsewhere;
    ToastText text;
    CHECK_FALSE(LastResortText(L"save_elsewhere", ToastLastResort(elsewhere), &text));  // the usual fallback
    SetToastLastResort(elsewhere, {L"D:\\Ombra", FolderRefusal::kBlocked});
    REQUIRE(LastResortText(L"save_elsewhere", ToastLastResort(elsewhere), &text));
    CHECK(text.title == L"Clip saved to D:\\Ombra");
    CHECK(text.detail == L"Output folder blocked");
    FolderCheck check;
    check.refusal = "no_folder";
    check.error = ERROR_ACCESS_DENIED;
    CHECK(RefusalOf(check) == FolderRefusal::kBlocked);
    check.error = ERROR_PATH_NOT_FOUND;
    CHECK(RefusalOf(check) == FolderRefusal::kMissing);
    // Write-protected on a volume that says it is writable: something blocks the folder.
    check.error = ERROR_WRITE_PROTECT;
    CHECK(RefusalOf(check) == FolderRefusal::kReadOnly);  // volume unknown
    check.volume_read_only = 0;
    CHECK(RefusalOf(check) == FolderRefusal::kBlocked);
    check.volume_read_only = 1;
    CHECK(RefusalOf(check) == FolderRefusal::kReadOnly);
    check.volume_read_only = -1;
    check.error = ERROR_FILE_NOT_FOUND;  // what Controlled Folder Access gives
    CHECK(RefusalOf(check) == FolderRefusal::kBlocked);
    SetToastLastResort(elsewhere, {L"D:\\Ombra", FolderRefusal::kFull});
    REQUIRE(LastResortText(L"record_saved", ToastLastResort(elsewhere), &text));
    CHECK(text.title == L"Recording saved to D:\\Ombra");
    CHECK(text.detail == L"Output folder full");
    ToastText ended{L"Recording saved", L"Why it ended", {}};
    REQUIRE(LastResortText(L"record_ended_driver", ToastLastResort(elsewhere), &ended));
    CHECK(ended.title.starts_with(L"Recording saved to "));
    CHECK(ended.detail == L"Why it ended");
    CHECK_FALSE(LastResortText(L"record_write_failed", ToastLastResort(elsewhere), &text));

    CHECK(RecordingSavedText(0).detail.empty());
    CHECK(RecordingSavedText(0).title == L"Recording saved");
    CHECK(RecordingSavedText(725).detail == L"12 min 5 s");
    CHECK(RecordingSavedText(3599.6).detail == L"1 h");
    CHECK(RecordingSavedText(4830).detail == L"1 h 20 min");
    CHECK(RecordingRecoveredText(725, 1).title == L"Recording recovered");
    CHECK(RecordingRecoveredText(725, 1).detail == L"12 min 5 s");
    CHECK(RecordingRecoveredText(725, 3).title == L"3 recordings recovered");
    CHECK(ClipRecoveredText(L"3K", 84, 1).title == L"Clip recovered");
    CHECK(ClipRecoveredText(L"3K", 84, 1).detail == L"3K · 1 min 24 s");
    CHECK(ClipRecoveredText(L"3K", 84, 1).stat == L"1 min 24 s");
    CHECK(ClipRecoveredText(L"", 30, 1).detail == L"30 s");
    CHECK(ClipRecoveredText(L"3K", 84, 2).title == L"2 clips recovered");
    CHECK(ClipRecoveredText(L"3K", 84, 2).detail.empty());
}

TEST_CASE("save: with nothing to save because recording is down, the answer says for how long") {
    CHECK(SaveRecordingDownText(200).title == L"Nothing to save");
    CHECK(SaveRecordingDownText(200).detail == L"Recording has been down for 3 min");
    CHECK(SaveRecordingDownText(59.9).detail == L"Recording has been down for 59 s");
    CHECK(SaveRecordingDownText(0).detail.empty());

    SaveRig rig(L"save-down");  // an empty ring
    PipelineSupervisor supervisor(60, 10000, 2, &rig.ring);
    rig.ctx.supervisor = &supervisor;
    supervisor.SetArmed(true);
    double told = -1;
    const auto save = [&] {
        return SaveReplay({&rig.ctx}, [&]() -> SaveFeedback {
            return [&](const ReplaySaveResults& r) { told = r.down_seconds; };
        }).get();
    };
    CHECK(save().outcome == SaveOutcome::kNothingNew);
    CHECK(told == 0);
    supervisor.TestSetOutage(RecordingOutage{std::chrono::steady_clock::now() - std::chrono::seconds(200), true});
    CHECK(save().outcome == SaveOutcome::kNothingNew);
    CHECK(told >= 200);
    CHECK(told < 230);
    rig.ctx.supervisor = nullptr;
}

TEST_CASE("save: with one display of two down, the clip says which, and nothing new isn't blamed on it") {
    SaveRig works(L"some-down-a"), broken(L"some-down-b");
    PipelineSupervisor works_sup(60, 10000, 2, &works.ring), broken_sup(60, 10000, 2, &broken.ring);
    works.ctx.supervisor      = &works_sup;
    broken.ctx.supervisor     = &broken_sup;
    broken.ctx.monitor_device = "\\\\.\\DISPLAY98";
    works_sup.SetArmed(true);
    broken_sup.SetArmed(true);
    broken_sup.TestSetOutage(RecordingOutage{std::chrono::steady_clock::now() - std::chrono::seconds(200), true});
    ReplaySaveResults told;
    const auto save = [&] {
        return SaveReplay({&works.ctx, &broken.ctx}, [&]() -> SaveFeedback {
            return [&](const ReplaySaveResults& r) { told = r; };
        }).get();
    };
    CHECK(save().outcome == SaveOutcome::kNothingNew);
    CHECK(told.down_seconds == 0);

    // The last 3 s by the real clock, which SaveReplay goes by.
    const H264Fixture& fx    = StandardFixture();
    const int64_t      start = QpcNow() - 3 * QpcFrequency();
    for (uint64_t t = 0; t < 3 * fx.fps; ++t) {
        const auto& au = fx.aus[t % fx.aus.size()];
        works.ring.Append(au.annexb.data(), au.annexb.size(), start + t * QpcFrequency() / fx.fps, t, au.idr);
    }
    CHECK(save().outcome == SaveOutcome::kSaved);
    CHECK(told.displays_down == DisplaysDown{1, 2, 98, false});
    CHECK(told.down_seconds == 0);
    works.ctx.supervisor = broken.ctx.supervisor = nullptr;
}

TEST_CASE("save: the toast carries the asking app's name, bounded") {
    SaveToastInfo info;
    CHECK(ToastApp(info).empty());  // the user's own save
    SetToastApp(info, L"Command line");
    CHECK(ToastApp(info) == L"Command line");

    // The longest hello name is 64 bytes of UTF-8: here 16 characters outside the BMP. Kept whole,
    // and so is a name that fills the buffer exactly.
    std::wstring astral;
    for (int i = 0; i < 16; ++i) astral += L"\U0001F3AE";
    SetToastApp(info, astral);
    CHECK(ToastApp(info) == astral);
    astral += astral;
    REQUIRE(astral.size() == kToastAppUnits);
    SetToastApp(info, astral);
    CHECK(ToastApp(info) == astral);

    // Longer than the buffer (no valid hello sends this): cut, never through a surrogate pair.
    SetToastApp(info, L"x" + astral);
    CHECK(ToastApp(info) == L"x" + astral.substr(0, kToastAppUnits - 2));

    // A mapping without its terminator (another process wrote it) still reads in bounds.
    std::fill(std::begin(info.app), std::end(info.app), L'a');
    CHECK(ToastApp(info) == std::wstring(kToastAppUnits, L'a'));
}

TEST_CASE("save: a toast carries an add-on's picture path whole or not at all") {
    SaveToastInfo info;
    CHECK(ToastIcon(info).empty());
    const std::wstring longest(kToastIconUnits, L'p');
    SetToastIcon(info, longest);
    CHECK(ToastIcon(info) == longest);
    SetToastIcon(info, longest + L"p");  // cut short it would name another file
    CHECK(ToastIcon(info).empty());
    std::fill(std::begin(info.icon), std::end(info.icon), L'a');  // no terminator: read in bounds
    CHECK(ToastIcon(info) == std::wstring(kToastIconUnits, L'a'));
}

TEST_CASE("save: an app's pending clip counts down to its end, then gives up past it") {
    constexpr int64_t f = 1000;
    const auto line = [](const ToastText& t) { return t.detail.empty() ? t.title : t.title + L", " + t.detail; };
    CHECK(line(PendingSaveText(0, 5000, f)) == L"Saving clip…");  // a hotkey save: no footage to come
    CHECK(line(PendingSaveText(30000, 5000, f)) == L"Recording clip, 25 s left");
    CHECK(line(PendingSaveText(30000, 5001, f)) == L"Recording clip, 25 s left");  // rounded up
    CHECK(line(PendingSaveText(30000, 29999, f)) == L"Recording clip, 1 s left");
    CHECK(line(PendingSaveText(30000, 30000, f)) == L"Saving clip…");
    CHECK(PendingTitleChangeQpc(30000, 5001, f) == 6000);  // "24 s left" from here
    CHECK(PendingTitleChangeQpc(30000, 29999, f) == 30000);
    CHECK(PendingTitleChangeQpc(30000, 30000, f) == 0);
    CHECK(PendingTitleChangeQpc(0, 5000, f) == 0);
    // An extended clip gives up 120 s past its end, not past the toast's start.
    CHECK(PendingGiveUpQpc(1000, 0, f) == 121000);
    CHECK(PendingGiveUpQpc(1000, 200000, f) == 320000);
}

TEST_CASE("save: a clip's toast names every app that asked, bounded") {
    CHECK(ToastAppNames({}).empty());
    CHECK(ToastAppNames({L"Tool"}) == L"Tool");
    CHECK(ToastAppNames({L"Tool", L"Other"}) == L"Tool, Other");
    const std::wstring mid_name(40, L'n');
    CHECK(ToastAppNames({mid_name, L"Other", L"Third"}) == mid_name + L", Other, Third");  // 54 units fit
    const std::wstring long_name(51, L'n');  // 65 units together
    CHECK(ToastAppNames({long_name, L"Other", L"Third"}) == long_name + L" and 2 more");
    // Even the first doesn't fit beside "and N more": cut, never through a surrogate pair.
    std::wstring astral;
    for (int i = 0; i < 32; ++i) astral += L"\U0001F3AE";
    const std::wstring named = ToastAppNames({astral, L"Other"});
    CHECK(named.size() <= kToastAppUnits);
    CHECK(named.ends_with(L" and 1 more"));
    const wchar_t last = named[named.size() - std::wstring_view(L" and 1 more").size() - 1];
    CHECK_FALSE((last >= 0xD800 && last <= 0xDBFF));

    // The end and the names travel together.
    SaveToastInfo info;
    SetToastLive(info, 12345, L"Tool, Other");
    const std::optional<ToastLive> live = ReadToastLive(info);
    REQUIRE(live);
    CHECK(live->end_qpc == 12345);
    CHECK(live->app == L"Tool, Other");
    CHECK(info.version == 2);
    info.version = 3;  // a writer stuck mid-write: no torn copy
    CHECK_FALSE(ReadToastLive(info));
    CHECK(ToastApp(info) == L"Tool, Other");
}

TEST_CASE("save: a failed save that wrote some files says how many, and offers a retry only when one can work") {
    ReplaySaveResult one, failed, busy, nothing;
    one.outcome       = SaveOutcome::kSaved;
    one.paths         = {L"a.mp4"};
    one.parts         = 1;
    failed.outcome    = SaveOutcome::kFailed;
    busy.outcome      = SaveOutcome::kBusy;
    nothing.outcome   = SaveOutcome::kNothingNew;
    const auto of = [](std::vector<ReplaySaveResult> monitors) {
        ReplaySaveResults r{SaveOutcome::kFailed, std::move(monitors), {}};
        r.can_repeat = true;
        return r;
    };
    CHECK(PartlySavedOf(of({one, failed})) == PartlySaved{1, 2, true, true});
    CHECK(PartlySavedOf(of({one, busy})) == PartlySaved{1, 2, true, true});
    ReplaySaveResult half = one;  // one of two parts, on the only display with footage
    half.outcome = SaveOutcome::kFailed;
    half.parts   = 2;
    CHECK(PartlySavedOf(of({half, nothing})) == PartlySaved{1, 2, false, true});
    CHECK(PartlySavedOf(of({half, one})) == PartlySaved{2, 3, true, true});
    ReplaySaveResult gone = failed;
    gone.retry_helps = false;
    CHECK(PartlySavedOf(of({one, gone})) == PartlySaved{1, 2, true, false});
    ReplaySaveResults clip = of({one, failed});
    clip.can_repeat = false;  // an app's clip
    CHECK_FALSE(PartlySavedOf(clip).retry);

    CHECK(std::wstring(SaveResultToast(of({one, failed}))) == L"save_partly");
    CHECK(std::wstring(SaveResultToast(of({failed, failed}))) == L"save_failed");
    CHECK(std::wstring(SaveResultToast(of({failed, nothing}))) == L"save_failed");
    ReplaySaveResults whole = of({one, one});
    whole.outcome = SaveOutcome::kSaved;
    CHECK_FALSE(PartlySavedOf(whole).Any());
    CHECK(std::wstring(SaveResultToast(whole)) == L"save_ok");

    CHECK(PartlySavedText({1, 2, false, true}).title == L"Saved 1 of 2 parts");
    CHECK(PartlySavedText({1, 2, true, true}).title == L"Saved 1 of 2 clips");
    CHECK(PartlySavedText({1, 2, true, true}).detail == L"Save again to retry the rest");
    CHECK(PartlySavedText({1, 2, true, false}).detail == L"See the log");
}

TEST_CASE("save: replay skips busy monitors and reports incomplete instead of success") {
    SaveRig first(L"busy-first"), second(L"busy-second");
    first.ctx.save_in_flight = true;
    int finishes = 0;
    SaveOutcome feedback = SaveOutcome::kSaved;
    const auto result = SaveReplay({&first.ctx, &second.ctx}, [&]() -> SaveFeedback {
        return [&](const ReplaySaveResults& r) { ++finishes; feedback = r.outcome; };
    }).get();
    CHECK(result.outcome == SaveOutcome::kFailed);
    CHECK(result.monitors[0].outcome == SaveOutcome::kBusy);
    CHECK(result.monitors[1].outcome == SaveOutcome::kNothingNew);
    CHECK(finishes == 1);
    CHECK(feedback == SaveOutcome::kFailed);
    CHECK(first.ctx.save_in_flight.load());
    CHECK_FALSE(second.ctx.save_in_flight.load());
    CHECK(SaveReplay({&first.ctx}).get().outcome == SaveOutcome::kBusy);
    first.ctx.save_in_flight = false;
}

TEST_CASE("save: one H.264 track plus one named AAC track per audio source") {
    SaveRig rig(L"tracks");
    const size_t desktop = rig.AddSource("Desktop", "desktop");
    const size_t discord = rig.AddSource("Discord", "discord");
    const size_t mic = rig.AddSource("Mic", "mic");
    rig.FeedVideo(0, 240);  // 0..4 s
    rig.FeedTone(desktop, 0.0, 4.0, {440.0, 0.5});
    rig.FeedTone(discord, 0.0, 4.0, {1000.0, 0.5});
    rig.FeedTone(mic, 0.0, 4.0, {2500.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();

    const ProbeInfo probe = Probe(file);
    REQUIRE_MESSAGE(probe.ok, probe.error);
    const auto video = probe.Of("video");
    const auto audio = probe.Of("audio");
    REQUIRE(video.size() == 1);
    CHECK(video[0].codec_name == "h264");
    CHECK(video[0].width == 320);
    CHECK(video[0].height == 180);
    REQUIRE(audio.size() == 3);
    const char* names[] = {"Desktop", "Discord", "Mic"};
    for (size_t i = 0; i < audio.size(); ++i) {
        CAPTURE(i);
        CHECK(audio[i].codec_name == "aac");
        CHECK(audio[i].sample_rate == 48000);
        CHECK(audio[i].channels == 2);
        CHECK(audio[i].title == names[i]);
    }
    CheckDecodesCleanly(file);

    // Window is [1 s, 4 s): ticks 60..239, starting on the IDR at tick 60.
    const VideoFrames frames = ProbeVideoFrames(file);
    CHECK(frames.count == 180);
    CHECK(frames.first_is_key);

    const double tones[] = {440.0, 1000.0, 2500.0};
    for (int track = 0; track < 3; ++track) {
        CAPTURE(track);
        const Pcm pcm = DecodeAudio(file, track);
        CHECK(pcm.Seconds() == doctest::Approx(3.0).epsilon(0.02));
        for (int tone = 0; tone < 3; ++tone) {
            CAPTURE(tone);
            const double amp = ToneAt(pcm, tones[tone], 1.25);
            if (tone == track) CHECK(amp == doctest::Approx(0.5).epsilon(kToneTolerance));
            else CHECK(amp < 0.02);
        }
    }
}

TEST_CASE("save: an overloaded encoder's clip passes the minimum by its length, not its sample count") {
    // 40 samples, one every 3 ticks at 60 fps: 2 s of footage, under one second's worth of samples.
    SaveRig rig(L"sparse_ticks");
    const H264Fixture& fx = StandardFixture();
    for (uint64_t i = 0; i < 40; ++i) {
        const auto& au = fx.aus[i];
        rig.ring.Append(au.annexb.data(), au.annexb.size(), rig.timeline.Tick(i * 3, fx.fps), i * 3, au.idr);
    }
    CHECK(rig.SaveAt(2.5) == SaveOutcome::kSaved);
}

TEST_CASE("save: audio is placed by QPC across a capture gap and a late start") {
    SaveRig rig(L"placement");
    const size_t game = rig.AddSource("Game", "game");
    const size_t late = rig.AddSource("Late", "late");
    rig.FeedVideo(0, 240);
    // Game's capture stops for 1.5..2.5 s (a per-app target exiting and relaunching): no packets.
    rig.FeedTone(game, 0.0, 1.5, {440.0, 0.5});
    rig.FeedTone(game, 2.5, 4.0, {440.0, 0.5});
    // Late only starts capturing at 2.0 s.
    rig.FeedTone(late, 2.0, 4.0, {1000.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    CheckDecodesCleanly(file);

    // File time 0 is engine time 1.0 s.
    const Pcm g = DecodeAudio(file, 0);
    CHECK(g.Seconds() == doctest::Approx(3.0).epsilon(0.02));
    CHECK(ToneAt(g, 440.0, 0.0) == doctest::Approx(0.5).epsilon(kToneTolerance));
    CHECK(Rms(g, FramesAt(0.6), FramesAt(0.8)) < 0.01);
    const auto resumed = FirstFrameAbove(g, 0.1, FramesAt(0.6));
    REQUIRE(resumed.has_value());
    CHECK(double(*resumed) / kRate == doctest::Approx(1.5).epsilon(0.02));

    const Pcm l = DecodeAudio(file, 1);
    CHECK(l.Seconds() == doctest::Approx(3.0).epsilon(0.02));
    CHECK(Rms(l, 0, FramesAt(0.9)) < 0.01);
    const auto started = FirstFrameAbove(l, 0.1);
    REQUIRE(started.has_value());
    CHECK(double(*started) / kRate == doctest::Approx(1.0).epsilon(0.02));
}

// Continuous encoding puts AAC frames on a fixed 1024-sample grid, so a save rarely starts on a
// frame boundary: MP4 trims the first frame with an edit list, and the audio must still land on
// the video to the sample. 1.0 s is timeline frame 48000, 896 samples into grid frame 46.
TEST_CASE("save: audio lines up with video to the sample across the grid offset") {
    SaveRig rig(L"grid");
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    rig.FeedTone(game, 2.5, 4.0, {1000.0, 0.8});  // onset 1.5 s into the [1 s, 4 s) window

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    CheckDecodesCleanly(file);
    const Pcm pcm = DecodeAudio(file, 0);
    const auto onset = FirstFrameAbove(pcm, 0.05);
    REQUIRE(onset.has_value());
    CHECK(std::abs(double(*onset) - 1.5 * kRate) <= 2.0);
}

// Gain is applied while mixing, so a change takes effect from when it's made: audio already in
// the buffer keeps the gain it was recorded with.
TEST_CASE("save: a gain change applies from the moment it's made, not to buffered audio") {
    SaveRig rig(L"gain_live");
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    rig.FeedTone(game, 0.0, 2.5, {440.0, 0.5});
    rig.Hub().EncodeThrough(rig.timeline.At(2.5));
    rig.Hub().SetSources({{"Game", "game", -6.0206}}, false);  // x0.5 from here on
    rig.FeedTone(game, 2.5, 4.0, {440.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const Pcm pcm = DecodeAudio(rig.SavedPath(), 0);
    CHECK(ToneAt(pcm, 440.0, 0.5) == doctest::Approx(0.5).epsilon(kToneTolerance));   // 1.5..2.0 s
    CHECK(ToneAt(pcm, 440.0, 2.0) == doctest::Approx(0.25).epsilon(kToneTolerance));  // 3.0..3.5 s
}

// Encoding the way the background thread does, a little at a time: a source that goes quiet for
// longer than kIdleSeconds pauses its track's encoder, and the save fills that span with silence
// without moving what comes after it.
TEST_CASE("save: a track paused while its source was idle keeps later audio in place") {
    SaveRig rig(L"idle_pause");
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    for (int step = 0; step < 80; ++step) {  // 50 ms steps; integer so 3.0 s is exactly 3.0
        const double t       = step * 0.05;
        const bool   playing = step < 30 || step >= 60;  // capture stops for 1.5..3.0 s
        if (playing) rig.FeedTone(game, t, t + 0.05, {440.0, 0.5});
        rig.Hub().EncodeThrough(rig.timeline.At(t + 0.05 - AudioTrackHub::kLagSeconds));
    }

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    CheckDecodesCleanly(file);
    const Pcm pcm = DecodeAudio(file, 0);
    CHECK(ToneAt(pcm, 440.0, 0.0) == doctest::Approx(0.5).epsilon(kToneTolerance));
    CHECK(Rms(pcm, FramesAt(0.6), FramesAt(1.3)) < 0.01);
    const auto resumed = FirstFrameAbove(pcm, 0.1, FramesAt(0.6));
    REQUIRE(resumed.has_value());
    CHECK(std::abs(double(*resumed) - 2.0 * kRate) <= 48.0);
    CHECK(ToneAt(pcm, 440.0, 2.2) == doctest::Approx(0.5).epsilon(kToneTolerance));
}

// A source that's behind (its packets arrive late) holds its track back instead of being encoded
// over with silence.
TEST_CASE("save: a lagging source's late audio is waited for, not replaced with silence") {
    SaveRig rig(L"late_packets");
    const size_t desktop = rig.AddSource("Desktop", "voice");
    const size_t mic     = rig.AddSource("Mic", "voice");
    rig.FeedVideo(0, 240);
    rig.FeedTone(desktop, 0.0, 2.0, {440.0, 0.5});
    rig.FeedTone(mic, 0.0, 1.8, {1000.0, 0.5});
    rig.Hub().EncodeThrough(rig.timeline.At(2.0));  // mic is 200 ms behind
    rig.FeedTone(desktop, 2.0, 4.0, {440.0, 0.5});
    rig.FeedTone(mic, 1.8, 4.0, {1000.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const Pcm pcm = DecodeAudio(rig.SavedPath(), 0);
    // Mixed tracks halve each member: the mic's tone runs straight through 1.8..2.0 s.
    CHECK(ToneAmplitude(pcm, 1000.0, FramesAt(0.75), FramesAt(0.3)) == doctest::Approx(0.25).epsilon(kToneTolerance));
}

TEST_CASE("save: sources sharing a group_id are mixed into one track") {
    SaveRig rig(L"groups");
    const size_t a = rig.AddSource("Discord", "voice");
    const size_t b = rig.AddSource("Mic", "voice");
    const size_t c = rig.AddSource("Desktop", "desktop");
    rig.FeedVideo(0, 240);
    rig.FeedTone(a, 0.0, 4.0, {440.0, 0.5});
    rig.FeedTone(b, 0.0, 4.0, {1000.0, 0.5});
    rig.FeedTone(c, 0.0, 4.0, {2500.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    const ProbeInfo probe = Probe(file);
    REQUIRE(probe.ok);
    const auto audio = probe.Of("audio");
    REQUIRE(audio.size() == 2);
    CHECK(audio[0].title == "Discord + Mic");
    CHECK(audio[1].title == "Desktop");

    // A group is scaled by its member count so simultaneous peaks can't clip.
    const Pcm mixed = DecodeAudio(file, 0);
    CHECK(ToneAt(mixed, 440.0, 1.0) == doctest::Approx(0.25).epsilon(kToneTolerance));
    CHECK(ToneAt(mixed, 1000.0, 1.0) == doctest::Approx(0.25).epsilon(kToneTolerance));
    CHECK(ToneAt(mixed, 2500.0, 1.0) < 0.02);

    const Pcm desktop = DecodeAudio(file, 1);
    CHECK(ToneAt(desktop, 2500.0, 1.0) == doctest::Approx(0.5).epsilon(kToneTolerance));
    CHECK(ToneAt(desktop, 440.0, 1.0) < 0.02);
}

TEST_CASE("save: a source with no packets in the window is skipped, not encoded as silence") {
    // Models a per-app source whose target process isn't running: the source is configured but
    // nothing was ever fed to it, so its track never encodes a frame.
    SaveRig rig(L"dead_source");
    const size_t desktop = rig.AddSource("Desktop", "desktop");
    rig.AddSource("NotRunning", "notrunning");  // never fed
    rig.FeedVideo(0, 240);
    rig.FeedTone(desktop, 0.0, 4.0, {440.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    const ProbeInfo probe = Probe(file);
    REQUIRE(probe.ok);
    const auto audio = probe.Of("audio");
    REQUIRE(audio.size() == 1);
    CHECK(audio[0].title == "Desktop");
}

TEST_CASE("save: a mixed group with every member silent is skipped entirely") {
    SaveRig rig(L"dead_group");
    rig.AddSource("Discord", "voice");   // never fed
    rig.AddSource("Mic", "voice");       // never fed
    const size_t desktop = rig.AddSource("Desktop", "desktop");
    rig.FeedVideo(0, 240);
    rig.FeedTone(desktop, 0.0, 4.0, {440.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    const ProbeInfo probe = Probe(file);
    REQUIRE(probe.ok);
    const auto audio = probe.Of("audio");
    REQUIRE(audio.size() == 1);
    CHECK(audio[0].title == "Desktop");
}

TEST_CASE("save: every source switched off writes a video-only file") {
    // Simple mode with Desktop and Mic both switched off: the watcher captures nothing, so no source
    // is ever fed.
    SaveRig rig(L"all_off");
    rig.AddSource("Desktop", "desktop");
    rig.AddSource("Mic", "mic");
    rig.FeedVideo(0, 240);

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    const ProbeInfo probe = Probe(file);
    REQUIRE(probe.ok);
    CHECK(probe.Of("audio").empty());
    CHECK(probe.Of("video").size() == 1);
    CheckDecodesCleanly(file);
}

TEST_CASE("save: a mixed group with one live member is still encoded") {
    SaveRig rig(L"half_dead_group");
    rig.AddSource("Discord", "voice");  // never fed
    const size_t mic = rig.AddSource("Mic", "voice");
    rig.FeedVideo(0, 240);
    rig.FeedTone(mic, 0.0, 4.0, {1000.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    const ProbeInfo probe = Probe(file);
    REQUIRE(probe.ok);
    const auto audio = probe.Of("audio");
    REQUIRE(audio.size() == 1);
    CHECK(audio[0].title == "Discord + Mic");
    // Still divided by the group's full member count (2), same as any other mixed group -- a
    // silent member isn't dropped from the mix divisor, only from the all-silent skip decision.
    CHECK(ToneAt(DecodeAudio(file, 0), 1000.0, 1.0) == doctest::Approx(0.25).epsilon(kToneTolerance));
}

TEST_CASE("save: gain_db scales only its own source") {
    SaveRig rig(L"gain");
    const size_t quiet = rig.AddSource("Quiet", "quiet", -6.0206);  // x0.5
    const size_t unity = rig.AddSource("Unity", "unity");
    rig.FeedVideo(0, 240);
    rig.FeedTone(quiet, 0.0, 4.0, {440.0, 0.5});
    rig.FeedTone(unity, 0.0, 4.0, {440.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    CHECK(ToneAt(DecodeAudio(file, 0), 440.0, 1.0) == doctest::Approx(0.25).epsilon(kToneTolerance));
    CHECK(ToneAt(DecodeAudio(file, 1), 440.0, 1.0) == doctest::Approx(0.5).epsilon(kToneTolerance));
}

TEST_CASE("save: full_mix_track appends a Full Mix of every source") {
    SaveRig rig(L"fullmix");
    const size_t a = rig.AddSource("Game", "game");
    const size_t b = rig.AddSource("Mic", "mic");
    rig.full_mix = true;
    rig.FeedVideo(0, 240);
    rig.FeedTone(a, 0.0, 4.0, {440.0, 0.5});
    rig.FeedTone(b, 0.0, 4.0, {1000.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const std::wstring file = rig.SavedPath();
    const ProbeInfo probe = Probe(file);
    REQUIRE(probe.ok);
    const auto audio = probe.Of("audio");
    REQUIRE(audio.size() == 3);
    CHECK(audio[2].title == "Full Mix");
    const Pcm mix = DecodeAudio(file, 2);
    CHECK(ToneAt(mix, 440.0, 1.0) == doctest::Approx(0.25).epsilon(kToneTolerance));
    CHECK(ToneAt(mix, 1000.0, 1.0) == doctest::Approx(0.25).epsilon(kToneTolerance));
}

TEST_CASE("save: a wrapped ring saves whole GOPs from a keyframe and decodes cleanly") {
    const H264Fixture& fx = StandardFixture();
    size_t gop_bytes = 0;
    for (size_t g = 0; g < fx.aus.size(); g += fx.gop) {
        size_t bytes = 0;
        for (size_t i = g; i < g + fx.gop; ++i) bytes += fx.aus[i].annexb.size();
        gop_bytes = (std::max)(gop_bytes, bytes);
    }

    SaveRig rig(L"wrap", gop_bytes * 3);
    rig.ctx.buffer_seconds = 60.0;
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 1800);  // 30 s into a ring that holds ~3 s
    rig.FeedTone(game, 0.0, 30.0, {440.0, 0.5});

    REQUIRE(rig.Save(30.0));
    const std::wstring file = rig.SavedPath();
    CheckDecodesCleanly(file);

    const VideoFrames frames = ProbeVideoFrames(file);
    CHECK(frames.first_is_key);
    CHECK(frames.count % fx.gop == 0);
    CHECK(frames.count >= 2 * fx.gop);
    CHECK(frames.count <= 3 * fx.gop);

    // Audio follows the video floor, not its own (much longer) ring.
    const Pcm pcm = DecodeAudio(file, 0);
    CHECK(pcm.Seconds() == doctest::Approx(double(frames.count) / fx.fps).epsilon(0.03));
}

TEST_CASE("save: truncate policy stops the next save from repeating footage") {
    SaveRig rig(L"truncate");
    rig.ctx.save_overlap_policy = "truncate";
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    rig.FeedTone(game, 0.0, 4.0, {440.0, 0.5});

    REQUIRE(rig.Save(4.0));
    CHECK(ProbeVideoFrames(rig.SavedPath()).count == 180);

    // Nothing new since the barrier: an immediate second save has nothing to write.
    CHECK(rig.SaveAt(4.0) == SaveOutcome::kNothingNew);

    rig.ctx.out_path = TestOutputPath(L"save\\truncate-second.mp4");
    rig.FeedVideo(240, 120);  // 4..6 s
    rig.FeedTone(game, 4.0, 6.0, {1000.0, 0.5});
    REQUIRE(rig.Save(6.0));
    const std::wstring second = rig.SavedPath();
    CHECK(ProbeVideoFrames(second).count == 120);  // 4..6 s, not the 3 s window
    const Pcm pcm = DecodeAudio(second, 0);
    CHECK(pcm.Seconds() == doctest::Approx(2.0).epsilon(0.03));
    CHECK(ToneAt(pcm, 440.0, 0.0) < 0.02);  // no audio from before the barrier either
    CHECK(ToneAt(pcm, 1000.0, 0.5) == doctest::Approx(0.5).epsilon(kToneTolerance));
}

TEST_CASE("save: under a second of new footage writes nothing and doesn't cut the next save") {
    SaveRig rig(L"short");
    rig.ctx.save_overlap_policy = "truncate";
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    rig.FeedTone(game, 0.0, 4.0, {440.0, 0.5});
    REQUIRE(rig.Save(4.0));

    // 0.25 s later, a double press. Live (2026-09-13) this wrote a 1-frame clip and reported success.
    rig.FeedVideo(240, 15);
    rig.FeedTone(game, 4.0, 4.25, {1000.0, 0.5});
    const std::wstring skipped = TestOutputPath(L"save\\short-skipped.mp4");
    rig.ctx.out_path = skipped;
    CHECK(rig.SaveAt(4.25) == SaveOutcome::kNothingNew);
    CHECK(GetFileAttributesW(skipped.c_str()) == INVALID_FILE_ATTRIBUTES);

    // A skipped save must not drop a barrier, or the next real clip loses footage: still 4..6 s.
    rig.ctx.out_path = TestOutputPath(L"save\\short-next.mp4");
    rig.FeedVideo(255, 105);
    rig.FeedTone(game, 4.25, 6.0, {1000.0, 0.5});
    REQUIRE(rig.Save(6.0));
    CHECK(ProbeVideoFrames(rig.SavedPath()).count == 120);
}

// '?' is reserved on NTFS regardless of which drives exist, so CreateDirectoryW fails for real (a
// control character, tried first in the old faulttest, is accepted and creates the folder).
TEST_CASE("save: an output folder that can't be created fails the save and leaves the buffer intact") {
    SaveRig rig(L"bad-folder");
    rig.ctx.save_overlap_policy = "truncate";  // a failed save must not cut the next one either
    rig.FeedVideo(0, 240);
    rig.ring.Truncate(1);  // an earlier save's cut, which the failed one must leave alone
    const int64_t cut = rig.ring.TruncateQpc();

    rig.ctx.out_path = TestOutputPath(L"save\\bad?folder\\clip.mp4");
    CHECK(rig.SaveAt(4.0) == SaveOutcome::kFailed);
    CHECK(rig.ring.TruncateQpc() == cut);

    rig.ctx.out_path = TestOutputPath(L"save\\bad-folder-retry.mp4");
    REQUIRE(rig.Save(4.0));
    CHECK(ProbeVideoFrames(rig.SavedPath()).count == 180);
}

// Instant Replay off, then a frame-rate change: the old footage stays and SaveContext has moved on.
TEST_CASE("save: a clip plays at its footage's frame rate, not the one configured since") {
    SaveRig rig(L"segment-fps");
    const H264Fixture& fx = StandardFixture();
    auto params = std::make_shared<SegmentParams>();
    params->codec_header = fx.sps_pps;
    params->width  = fx.width;
    params->height = fx.height;
    params->fps    = fx.fps;
    rig.ring.SetBaseSegmentParams(params);
    rig.ctx.fps = fx.fps * 2;
    rig.FeedVideo(0, 240);

    REQUIRE(rig.Save(4.0));
    const VideoFrames frames = ProbeVideoFrames(rig.SavedPath());
    REQUIRE(frames.count > 1);
    CHECK(frames.last_pts_s - frames.first_pts_s == doctest::Approx(double(frames.count - 1) / fx.fps).epsilon(0.01));
}

TEST_CASE("save: markers in the window become chapters and the markers tag, placed on the file's clock") {
    MarkerTimeline timeline;
    SaveRig rig(L"markers");
    rig.ctx.markers = &timeline;
    rig.FeedVideo(0, 240);  // 0..4 s; the 3 s window starts on the keyframe at 1 s
    auto place = [&](double at_s, MarkerType type, const char* label) {
        Marker m;
        m.qpc   = rig.timeline.At(at_s);
        m.type  = type;
        m.label = label;
        m.owner = "Tool";
        REQUIRE(timeline.Add(m, "command line", rig.timeline.At(0)) == MarkerTimeline::AddResult::kAdded);
    };
    place(0.5, MarkerType::kDeath, "");     // before the file: left out
    place(2.0, MarkerType::kKill, "Ace");
    place(4.0, MarkerType::kWin, "");       // the moment of the save, past the last frame: on it
    place(4.5, MarkerType::kGeneric, "");  // after the save: left out

    REQUIRE(rig.Save(4.0));
    const ProbeInfo info = Probe(rig.SavedPath());
    REQUIRE_MESSAGE(info.ok, info.error);
    const double last_frame_s = 179.0 / StandardFixture().fps;  // the file's 180th frame
    REQUIRE(info.chapters.size() == 3);
    CHECK(info.chapters[0].title == kStartChapter);
    CHECK(info.chapters[1].title == "Ace \xC2\xB7 Tool");
    CHECK(info.chapters[1].start_s == doctest::Approx(1.0).epsilon(0.002));
    CHECK(info.chapters[2].title == "Win \xC2\xB7 Tool");
    CHECK(info.chapters[2].start_s == doctest::Approx(last_frame_s).epsilon(0.002));
    REQUIRE(info.format_tags.count("markers") == 1);
    const std::string& tag = info.format_tags.at("markers");
    CHECK(tag.find(R"("kind":"kill")") != std::string::npos);
    CHECK(tag.find(R"("label":"Ace")") != std::string::npos);
    CHECK(tag.find(R"("kind":"death")") == std::string::npos);
    CHECK(tag.find(R"("kind":"generic")") == std::string::npos);

    // The footage stopped at 4 s (capture paused). Saved at 7 s: a marker half a second past the
    // last frame still lands on it, one 2.5 s past it isn't this file's.
    place(6.5, MarkerType::kLoss, "");
    rig.ctx.buffer_seconds = 5.0;
    REQUIRE(rig.Save(7.0));
    const ProbeInfo late = Probe(rig.SavedPath());
    REQUIRE_MESSAGE(late.ok, late.error);
    REQUIRE(late.format_tags.count("markers") == 1);
    CHECK(late.format_tags.at("markers").find(R"("kind":"generic")") != std::string::npos);
    CHECK(late.format_tags.at("markers").find(R"("kind":"loss")") == std::string::npos);
}

TEST_CASE("save: an earlier clip's save is a chapter in a later file covering it") {
    MarkerTimeline timeline;
    SaveRig rig(L"clip-saved-marker");
    rig.ctx.markers = &timeline;
    rig.FeedVideo(0, 240);
    PlaceClipSavedMarker({&rig.ctx}, rig.timeline.At(2.0), "Tool");
    PlaceClipSavedMarker({&rig.ctx}, rig.timeline.At(3.0), "");

    REQUIRE(rig.Save(4.0));
    const ProbeInfo info = Probe(rig.SavedPath());
    REQUIRE_MESSAGE(info.ok, info.error);
    REQUIRE(info.chapters.size() == 3);
    CHECK(info.chapters[1].title == "Clip saved \xC2\xB7 Tool");
    CHECK(info.chapters[1].start_s == doctest::Approx(1.0).epsilon(0.002));
    CHECK(info.chapters[2].title == "Clip saved");
    const std::string& tag = info.format_tags.at("markers");
    CHECK(tag.find(R"("kind":"clip_saved","label":"Tool","app":"Ombra")") != std::string::npos);
}

TEST_CASE("save: a bookmark is a chapter in the clip that covers it, and needs footage to land") {
    MarkerTimeline timeline;
    SaveRig rig(L"bookmark");
    rig.ctx.markers = &timeline;
    CHECK(PlaceBookmark({&rig.ctx}, rig.timeline.At(1.0)) == BookmarkResult::kNoFootage);  // nothing held yet
    rig.FeedVideo(0, 240);  // 0..4 s; the 3 s window starts on the keyframe at 1 s
    CHECK(PlaceBookmark({&rig.ctx}, rig.timeline.At(2.5)) == BookmarkResult::kAdded);
    CHECK(PlaceBookmark({&rig.ctx}, rig.timeline.At(9.0)) == BookmarkResult::kNoFootage);  // past the footage

    REQUIRE(rig.Save(4.0));
    const ProbeInfo info = Probe(rig.SavedPath());
    REQUIRE_MESSAGE(info.ok, info.error);
    REQUIRE(info.chapters.size() == 2);
    CHECK(info.chapters[1].title == kBookmarkLabel);  // the user's own: no app after it
    CHECK(info.chapters[1].start_s == doctest::Approx(1.5).epsilon(0.002));
    CHECK(info.format_tags.at("markers").find(R"("label":"Bookmark")") != std::string::npos);
}

TEST_CASE("save: frames the pacer dropped keep their time, so video stays as long as its audio") {
    SaveRig rig(L"dropped-ticks");
    const size_t game = rig.AddSource("Game", "game");
    const H264Fixture& fx = StandardFixture();
    // An encoder managing half the frame rate: every second tick, indexed as the pacer does.
    for (uint64_t t = 0; t < 240; t += 2) {
        const auto& au = fx.aus[(t / 2) % fx.aus.size()];
        rig.ring.Append(au.annexb.data(), au.annexb.size(), rig.timeline.Tick(t, fx.fps), t, au.idr);
    }
    rig.FeedTone(game, 0.0, 4.0, {440.0, 0.5});

    REQUIRE(rig.Save(4.0));
    const VideoFrames frames = ProbeVideoFrames(rig.SavedPath());
    const double video_s = frames.last_pts_s - frames.first_pts_s + 2.0 / fx.fps;
    // The 3 s window starts at 1 s, inside the GOP that starts at 0 (the fixture's 60-AU GOP, every
    // second tick), so the save starts at 0: 120 frames that last 4 s. Counted as consecutive ticks
    // they would last 2 s.
    CHECK(frames.count == 120);
    CHECK(video_s == doctest::Approx(4.0).epsilon(0.03));
    CHECK(DecodeAudio(rig.SavedPath(), 0).Seconds() == doctest::Approx(video_s).epsilon(0.03));
}

// A save starts at the keyframe at or before its floor (Ring::PinCovering), up to a keyframe
// interval early. The audio rings keep that far back too (AudioRingMaxAgeQpc), or the clip's first
// seconds would be silence.
TEST_CASE("save: a long keyframe interval still gets audio from the clip's first frame") {
    SaveRig rig(L"long-gop-audio");
    rig.ring.SetMaxAge(RingMaxAgeQpc(rig.ctx.buffer_seconds));
    const size_t game = rig.AddSource("Game", "game");
    rig.Hub().Resize(AudioTrackHub::SizeFor(rig.ctx.buffer_seconds, 192, AudioRingMaxAgeQpc(rig.ctx.buffer_seconds)));
    const H264Fixture& fx = StandardFixture();
    // Every fourth tick: the fixture's 60-AU GOP lasts 4 s, keyframes at 0, 4, 8, ... s.
    REQUIRE(fx.fps == 60);
    for (uint64_t t = 0; t < 1200; t += 4) {
        const auto& au = fx.aus[(t / 4) % fx.aus.size()];
        rig.ring.Append(au.annexb.data(), au.annexb.size(), rig.timeline.Tick(t, fx.fps), t, au.idr);
    }
    for (double from = 0.0; from < 20.0; from += 2.0) {  // the hub stages only 4 s un-encoded
        rig.FeedTone(game, from, from + 2.0, {440.0, 0.5});
        rig.Hub().EncodeThrough(rig.timeline.At(from + 2.0));
    }

    // Floor 14.5 s: the keyframe at 12 s is 2.5 s before it, past the video's 2 s age slack.
    REQUIRE(rig.Save(17.5));
    const VideoFrames frames = ProbeVideoFrames(rig.SavedPath());
    const double video_s = frames.last_pts_s - frames.first_pts_s + 4.0 / fx.fps;
    CHECK(video_s == doctest::Approx(5.5).epsilon(0.03));
    const Pcm audio = DecodeAudio(rig.SavedPath(), 0);
    CHECK(audio.Seconds() == doctest::Approx(video_s).epsilon(0.03));
    CHECK(ToneAt(audio, 440.0, 0.1) > 0.3);  // tone from the start, not padded silence
}

TEST_CASE("save: a clip that fails to write leaves its footage for a retry under truncate") {
    SaveRig rig(L"failed-write");
    rig.ctx.save_overlap_policy = "truncate";
    rig.FeedVideo(0, 240);
    const size_t  barriers = rig.ring.BarrierCount();
    const int64_t cut      = rig.ring.TruncateQpc();

    // A folder at the clip's own path: the folder check passes and the file can't be opened, the
    // same path through the mux as a disk that fills up.
    const std::wstring blocked = TestOutputPath(L"save\\failed-write-blocked.mp4");
    CreateDirectoryW(blocked.c_str(), nullptr);
    rig.ctx.out_path = blocked;
    CHECK(rig.SaveAt(4.0) == SaveOutcome::kFailed);
    CHECK(rig.ring.TruncateQpc() == cut);

    rig.ctx.out_path = TestOutputPath(L"save\\failed-write-retry.mp4");
    REQUIRE(rig.Save(4.0));
    CHECK(ProbeVideoFrames(rig.SavedPath()).count == 180);
    CHECK(rig.ring.TruncateQpc() > cut);  // a written clip still cuts the next one
    CHECK(rig.ring.BarrierCount() == barriers);  // and starts no segment
    CHECK(rig.SaveAt(4.0) == SaveOutcome::kNothingNew);
}

namespace {
// An output.root that can't be created, as a drive letter with nothing on it: a file in its path.
std::string UnreachableRoot(const wchar_t* name) {
    const std::wstring blocker = TestOutputPath(name);
    std::ofstream(blocker) << "a file, not a folder";
    return NarrowUtf8(blocker + L"\\clips");
}

void FeedRecent(SaveRig& rig) {
    const auto& fx = StandardFixture();
    const int64_t start = QpcNow() - 2 * QpcFrequency();
    for (uint64_t t = 0; t < 2 * fx.fps; ++t) {
        const auto& au = fx.aus[t % fx.aus.size()];
        rig.ring.Append(au.annexb.data(), au.annexb.size(), start + t * QpcFrequency() / fx.fps, t, au.idr);
    }
}
}  // namespace

TEST_CASE("EnsureParentDir: a network share's root is never created, what's under it is") {
    CHECK(FirstCreatableDirOffset(L"C:\\Videos\\Ombra") == 2);
    CHECK(FirstCreatableDirOffset(L"Videos\\Ombra") == 0);
    CHECK(FirstCreatableDirOffset(L"\\\\nas\\clips") == std::wstring::npos);
    CHECK(FirstCreatableDirOffset(L"\\\\nas") == std::wstring::npos);
    CHECK(FirstCreatableDirOffset(L"\\\\nas\\clips\\Game") == 11);
    CHECK(FirstCreatableDirOffset(L"//nas/clips/Game") == 11);
    CHECK(FirstCreatableDirOffset(L"\\\\?\\UNC\\nas\\clips") == std::wstring::npos);
    CHECK(FirstCreatableDirOffset(L"\\\\?\\UNC\\nas\\clips\\Game") == 17);
    CHECK(FirstCreatableDirOffset(L"\\\\?\\C:\\Videos") == 6);

    // For real where the admin share answers, always under %TEMP%.
    const std::wstring local = TestOutputPath(L"save\\unc\\sub\\clip.mp4");
    if (local.size() > 3 && local[1] == L':') {
        const std::wstring share = std::wstring(L"\\\\localhost\\") + local[0] + L"$";
        if (GetFileAttributesW(share.c_str()) != INVALID_FILE_ATTRIBUTES) {
            CHECK(EnsureParentDir(share + local.substr(2)));
            CHECK(GetFileAttributesW((share + local.substr(2, local.find_last_of(L'\\') - 2)).c_str()) != INVALID_FILE_ATTRIBUTES);
        } else {
            MESSAGE("no admin share here: only the offsets were checked");
        }
    }
}

TEST_CASE("PickWritablePath: the wanted folder, else the fallback, else nothing") {
    const std::wstring good = TestOutputPath(L"pick\\good\\shot.png");
    const std::wstring other = TestOutputPath(L"pick\\other\\shot.png");
    const std::string  dead_root = UnreachableRoot(L"pick-blocker");
    const std::wstring dead = std::wstring(dead_root.begin(), dead_root.end()) + L"\\shot.png";

    CHECK(PickWritablePath(good, other, 1024) == good);
    CHECK(PickWritablePath(dead, other, 1024) == other);
    CHECK(PickWritablePath(dead, L"", 1024).empty());
    CHECK(PickWritablePath(dead, dead, 1024).empty());
    // No disk has this much room, so a full disk falls through the same way.
    CHECK(PickWritablePath(good, L"", UINT64_MAX).empty());
    CHECK_FALSE(std::filesystem::exists(good + L".probe"));
}

TEST_CASE("CheckFolder: says why a folder can't take a file, with the room it has") {
    const std::wstring good = TestOutputPath(L"refusal\\good\\clip.mp4");
    const std::string  dead_root = UnreachableRoot(L"refusal-blocker");
    const FolderCheck  takes = CheckFolder(good, 1024);
    CHECK(takes.refusal.empty());
    CHECK(takes.free_bytes > 0);
    CHECK(takes.free_bytes != UINT64_MAX);
    const FolderCheck full = CheckFolder(good, UINT64_MAX);
    CHECK(full.refusal == "full");
    CHECK(full.free_bytes != UINT64_MAX);  // read before refusing
    const FolderCheck missing = CheckFolder(std::wstring(dead_root.begin(), dead_root.end()) + L"\\clip.mp4", 1024);
    CHECK(missing.refusal == "no_folder");
    CHECK(missing.error == ERROR_PATH_NOT_FOUND);  // the reason reaches the log and the report
    CHECK(full.error == 0);
    CHECK(missing.free_bytes == UINT64_MAX);  // unknown, never a 0 that reads as a full disk
    CHECK(missing.failed_dir == WideFromUtf8(dead_root));  // the first folder that wouldn't come
    CHECK(takes.failed_dir.empty());
}

TEST_CASE("FolderRefusalContext: places the refused folder without naming a path") {
    const std::wstring videos = L"C:\\Users\\a\\Videos";
    CHECK(std::string(FailedDirPlace(L"", videos)).empty());
    CHECK(std::string(FailedDirPlace(L"C:\\Users\\a\\Videos", videos)) == "videos");
    CHECK(std::string(FailedDirPlace(L"c:/users/a/videos/", videos)) == "videos");
    CHECK(std::string(FailedDirPlace(L"C:\\Users\\a\\Videos\\Ombra", videos)) == "in_videos");
    CHECK(std::string(FailedDirPlace(L"C:\\Users\\a", videos)) == "above_videos");
    CHECK(std::string(FailedDirPlace(L"C:\\Users\\a\\Videos2", videos)) == "elsewhere");  // a prefix, not a parent
    CHECK(std::string(FailedDirPlace(L"D:\\Clips", videos)) == "elsewhere");
    CHECK(std::string(FailedDirPlace(L"D:\\Clips", L"")) == "elsewhere");
    CHECK(std::string(FailedDirPlace(L"\\\\?\\C:\\Users\\a\\Videos\\Ombra", videos)) == "in_videos");
    CHECK(std::string(FailedDirPlace(L"\\\\?\\UNC\\nas\\v\\x", L"\\\\nas\\v")) == "in_videos");

    const std::vector<std::wstring> onedrive = {L"C:\\Users\\a\\OneDrive", L""};
    CHECK(std::string(VideosPlace(L"C:\\Users\\a\\Videos", L"C:\\Users\\a", onedrive)) == "profile");
    CHECK(std::string(VideosPlace(L"C:\\Users\\a\\OneDrive\\Videos", L"C:\\Users\\a", onedrive)) == "onedrive");
    CHECK(std::string(VideosPlace(L"D:\\Videos", L"C:\\Users\\a", onedrive)) == "elsewhere");
    CHECK(std::string(VideosPlace(L"", L"C:\\Users\\a", onedrive)) == "unknown");

    const std::string mode = ControlledFolderAccessMode();  // this machine's: any of the documented answers
    CHECK_FALSE(mode.empty());

    FolderCheck refused;
    CHECK(FolderRefusalContext(refused).empty());
    refused.refusal    = "no_folder";
    refused.failed_dir = L"Z:\\nowhere";
    const auto context = FolderRefusalContext(refused);
    REQUIRE(context.size() == 5);
    CHECK(context[0] == std::pair<std::string, std::string>{"failed_dir", "elsewhere"});
    CHECK(context[4] == std::pair<std::string, std::string>{"volume_read_only", "unknown"});
    for (const auto& [key, value] : context) CHECK(value.find('\\') == std::string::npos);  // never a path
    refused.refusal          = "not_writable";  // a folder that exists but refuses the file: same context
    refused.volume_read_only = 0;
    const auto not_writable = FolderRefusalContext(refused);
    REQUIRE(not_writable.size() == 5);
    CHECK(not_writable[4].second == "0");
    refused.refusal = "full";
    CHECK(FolderRefusalContext(refused).empty());
}

TEST_CASE("CheckFolder: asks the volume only for a write-protect refusal") {
    // A file in place of the folder to create: refused with another error, so the volume isn't asked.
    const std::wstring blocker = TestOutputPath(L"checkfolder-volume\\blocker");
    REQUIRE(EnsureParentDir(blocker));
    HANDLE h = CreateFileW(blocker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    CloseHandle(h);
    const FolderCheck check = CheckFolder(blocker + L"\\sub\\clip.mp4", 1);
    CHECK(check.refusal == "no_folder");
    CHECK(check.error != ERROR_WRITE_PROTECT);
    CHECK(check.volume_read_only == -1);
    CHECK(CheckFolder(TestOutputPath(L"checkfolder-volume\\ok\\clip.mp4"), 1).refusal.empty());
}

TEST_CASE("save: an output folder that can't take the clip writes it to the fallback and says so") {
    SaveRig rig(L"fallback");
    FeedRecent(rig);
    rig.ctx.out_path = L"out\\ombra.mp4";
    rig.ctx.output_root = UnreachableRoot(L"save-fallback-blocker");
    rig.ctx.fallback_root = TestOutputPath(L"save\\fallback-root");

    bool feedback_fell_back = false;
    const auto result = SaveReplay({&rig.ctx}, [&]() -> SaveFeedback {
        return [&](const ReplaySaveResults& r) { feedback_fell_back = r.monitors[0].fell_back; };
    }).get();

    REQUIRE(result.outcome == SaveOutcome::kSaved);
    CHECK(feedback_fell_back);
    CHECK(result.monitors[0].fell_back);
    CHECK(result.monitors[0].path.rfind(rig.ctx.fallback_root, 0) == 0);
    CheckDecodesCleanly(result.monitors[0].path);
    // The probe leaves nothing beside the clip.
    CHECK(GetFileAttributesW((result.monitors[0].path + L".probe").c_str()) == INVALID_FILE_ATTRIBUTES);
}

TEST_CASE("save: a last-resort folder takes the clip only when the output folder and the fallback refuse it") {
    SaveRig rig(L"last-resort");
    FeedRecent(rig);
    rig.ctx.out_path = L"out\\ombra.mp4";
    rig.ctx.output_root = UnreachableRoot(L"save-last-blocker");
    const std::string blocked = UnreachableRoot(L"save-last-blocker2");
    const std::wstring blocked_dir(blocked.begin(), blocked.end());
    const std::wstring last = TestOutputPath(L"save\\last-resort-root");
    // The tests share one OMBRA_HOME: a folder left remembered is one more the Clips screen lists.
    struct Forget {
        static void Now() { DeleteFileW((Instance().data_dir + L"\\last_resort_folders.txt").c_str()); }
        Forget() { Now(); }
        ~Forget() { Now(); }
    } forget;
    int asked = 0;
    rig.ctx.last_resorts = [&](uint64_t bytes) {
        ++asked;
        CHECK(bytes > 0);
        return std::vector<std::wstring>{blocked_dir, last};
    };

    SUBCASE("the fallback takes it: no drive is looked at") {
        rig.ctx.fallback_root = TestOutputPath(L"save\\last-resort-unused");
        const auto result = SaveReplay({&rig.ctx}).get();
        REQUIRE(result.outcome == SaveOutcome::kSaved);
        CHECK(asked == 0);
        CHECK(result.monitors[0].last_resort.folder.empty());
    }
    SUBCASE("both refuse: the first drive that takes it, remembered for the Clips screen") {
        rig.ctx.fallback_root = blocked_dir;
        const auto result = SaveReplay({&rig.ctx}).get();
        REQUIRE(result.outcome == SaveOutcome::kSaved);
        CHECK(result.monitors[0].fell_back);
        CHECK(result.monitors[0].last_resort.folder == last);
        CHECK(result.monitors[0].path.rfind(last + L"\\", 0) == 0);
        CheckDecodesCleanly(result.monitors[0].path);
        RememberLastResortDir(last);  // twice is once
        const std::vector<std::wstring> used = UsedLastResortDirs();
        CHECK(std::count(used.begin(), used.end(), last) == 1);
    }
}

TEST_CASE("save: a reachable output folder doesn't fall back") {
    SaveRig rig(L"no-fallback");
    FeedRecent(rig);
    rig.ctx.out_path = L"out\\ombra.mp4";
    rig.ctx.output_root = NarrowUtf8(TestOutputPath(L"save\\no-fallback-root"));
    rig.ctx.fallback_root = TestOutputPath(L"save\\no-fallback-unused");

    const auto result = SaveReplay({&rig.ctx}).get();
    REQUIRE(result.outcome == SaveOutcome::kSaved);
    CHECK_FALSE(result.monitors[0].fell_back);
    CHECK(result.monitors[0].path.rfind(TestOutputPath(L"save\\no-fallback-root"), 0) == 0);
}

TEST_CASE("save: with no usable fallback the save fails and keeps its footage") {
    SaveRig rig(L"no-usable-fallback");
    FeedRecent(rig);
    rig.ctx.out_path = L"out\\ombra.mp4";
    rig.ctx.output_root = UnreachableRoot(L"save-nofallback-blocker");
    SUBCASE("no fallback set") {}
    SUBCASE("the fallback is the folder that failed") {
        rig.ctx.fallback_root = std::wstring(rig.ctx.output_root.begin(), rig.ctx.output_root.end());
    }
    SUBCASE("the fallback can't take it either") {
        const std::string other = UnreachableRoot(L"save-nofallback-blocker2");
        rig.ctx.fallback_root = std::wstring(other.begin(), other.end());
    }
    const auto result = SaveReplay({&rig.ctx}).get();
    CHECK(result.outcome == SaveOutcome::kFailed);
    CHECK_FALSE(result.monitors[0].fell_back);

    rig.ctx.output_root = NarrowUtf8(TestOutputPath(L"save\\no-usable-fallback-retry"));
    CHECK(SaveReplay({&rig.ctx}).get().outcome == SaveOutcome::kSaved);
}

TEST_CASE("save: pressed after the game closed and the buffer disarmed, it still has the game") {
    // Only in games disarms once the game is gone (controller.h). Nothing is appended after that,
    // so the save window [press - buffer, press] reaches back into the footage the ring kept, until
    // Ring::ReleaseIfIdle frees it a whole max age later.
    SaveRig rig(L"after-close");
    rig.ctx.buffer_seconds = 10.0;
    rig.ring.SetMaxAge(RingMaxAgeQpc(rig.ctx.buffer_seconds));
    rig.FeedVideo(0, 360);  // the game: 0..6 s, then it closes and the pipeline disarms

    CHECK_FALSE(rig.ring.ReleaseIfIdle(rig.timeline.At(12.0)));  // not idle a whole max age yet
    REQUIRE(rig.Save(12.0));                                     // pressed 6 s after it closed
    CHECK(ProbeVideoFrames(rig.SavedPath()).count == 240);        // 2..6 s: all of it in the window
    CheckDecodesCleanly(rig.SavedPath());

    CHECK(rig.ring.ReleaseIfIdle(rig.timeline.At(6.0 + 12.5)));  // gone once no save could reach it
}

namespace {
// save_context.h's GameFolderSource is the seam that makes
// this test possible without a real BufferController (which needs a real PipelineSupervisor and
// unconditionally opens a GpuLoadWatcher/PDH query in its constructor).
class FakeGameFolderSource : public GameFolderSource {
public:
    explicit FakeGameFolderSource(std::wstring folder) : folder_(std::move(folder)) {}
    std::wstring CurrentGameFolder() const override { return folder_; }

private:
    std::wstring folder_;
};
}  // namespace

// The real engine hands DoSave the "out\ombra.mp4" sentinel, which switches on output_root +
// output_filename templating.
TEST_CASE("save: per_game_folders nests the save under the controller's current game folder") {
    SaveRig rig(L"unused");
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    rig.FeedTone(game, 0.0, 4.0, {440.0, 0.5});

    // Each SUBCASE re-enters this whole TEST_CASE from the top (doctest), so a shared root/filename
    // across subcases would have the second write collide with the first's leftover file and pick
    // up a "_001" suffix from the never-overwrite path below -- same reason the templated-paths test
    // above uses a fresh folder per pass. One subfolder per subcase instead.
    static int pass = 0;
    const std::wstring root = TestOutputPath(L"pgf" + std::to_wstring(pass++));
    rig.ctx.out_path        = L"out\\ombra.mp4";
    rig.ctx.output_root     = NarrowUtf8(root);
    rig.ctx.output_filename = "clip.mp4";

    SUBCASE("per_game_folders on, a game is armed: nests under the sanitized game name") {
        FakeGameFolderSource folder(L"League of Legends");
        rig.ctx.controller       = &folder;
        rig.ctx.per_game_folders = true;
        REQUIRE(rig.Save(4.0));
        CHECK(NarrowUtf8(rig.SavedPath()) == NarrowUtf8(root) + "\\League of Legends\\clip.mp4");
    }
    SUBCASE("per_game_folders on, no game armed (empty folder): saves flat, not into a stray folder") {
        FakeGameFolderSource folder(L"");
        rig.ctx.controller       = &folder;
        rig.ctx.per_game_folders = true;
        REQUIRE(rig.Save(4.0));
        CHECK(NarrowUtf8(rig.SavedPath()) == NarrowUtf8(root) + "\\clip.mp4");
    }
    SUBCASE("per_game_folders off: saves flat even with a game armed") {
        FakeGameFolderSource folder(L"League of Legends");
        rig.ctx.controller       = &folder;
        rig.ctx.per_game_folders = false;
        REQUIRE(rig.Save(4.0));
        CHECK(NarrowUtf8(rig.SavedPath()) == NarrowUtf8(root) + "\\clip.mp4");
    }
    CheckDecodesCleanly(rig.SavedPath());
}

TEST_CASE("save: templated output paths create missing folders and never overwrite") {
    SaveRig rig(L"unused");
    const size_t game = rig.AddSource("Game", "game");
    rig.FeedVideo(0, 240);
    rig.FeedTone(game, 0.0, 4.0, {440.0, 0.5});

    static int pass = 0;  // doctest re-enters the case once per SUBCASE; each needs fresh folders
    const std::wstring root = TestOutputPath(L"paths" + std::to_wstring(pass++) + L"\\missing1\\missing2");
    REQUIRE(GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES);
    rig.ctx.out_path         = L"out\\ombra.mp4";
    rig.ctx.output_root      = NarrowUtf8(root);
    rig.ctx.output_filename  = "clip{monitor_suffix}.mp4";
    rig.ctx.monitor_suffix   = L" - DISPLAY2";

    SUBCASE("flat file, a repeat gets a suffix") {
        const char* expected[] = {"clip - DISPLAY2.mp4", "clip - DISPLAY2_001.mp4", "clip - DISPLAY2_002.mp4"};
        for (const char* name : expected) {
            REQUIRE(rig.Save(4.0));
            CHECK(NarrowUtf8(rig.SavedPath()) == NarrowUtf8(root) + "\\" + name);
        }
        for (const char* name : expected) {
            CAPTURE(name);
            CHECK(GetFileAttributesW((root + L"\\" + WideFromUtf8(name)).c_str()) != INVALID_FILE_ATTRIBUTES);
        }
    }
    SUBCASE("N>1 monitors: one folder per press, file named by monitor label") {
        rig.ctx.monitor_label = L"DISPLAY2";
        const std::wstring group = L"press 2026-09-13 22-00-00";
        REQUIRE(rig.Save(4.0, &group));
        CHECK(NarrowUtf8(rig.SavedPath()) == NarrowUtf8(root + L"\\" + group + L"\\DISPLAY2.mp4"));
    }
    CheckDecodesCleanly(rig.SavedPath());
}

TEST_CASE("save: repeated saves do not grow private bytes") {
    SaveRig rig(L"soak");
    std::vector<size_t> sources = {rig.AddSource("A", "a"), rig.AddSource("B", "b"), rig.AddSource("C", "c")};
    rig.FeedVideo(0, 240);
    for (size_t i = 0; i < sources.size(); ++i) rig.FeedTone(sources[i], 0.0, 4.0, {440.0 * (i + 1), 0.3});

    auto private_mb = [] {
        double ws = 0, priv = 0;
        REQUIRE(GetProcessRssMb(ws, priv));
        return priv;
    };

    constexpr int kWarmup = 20, kBatch = 100, kBatches = 4;
    for (int i = 0; i < kWarmup; ++i) REQUIRE(rig.Save(4.0));
    std::vector<double> mb = {private_mb()};
    for (int b = 0; b < kBatches; ++b) {
        for (int i = 0; i < kBatch; ++i) REQUIRE(rig.Save(4.0));
        mb.push_back(private_mb());
    }
    std::string curve;
    for (double v : mb) curve += std::to_string(v).substr(0, 6) + " ";
    MESSAGE("private MB after warm-up then every " << kBatch << " saves: " << curve);
    // Samples jitter by ~3 MB between batches (heap/Media Foundation), so a per-batch delta is noise.
    // 400 saves leaking 20 KB each would add 8 MB, above the jitter. Not under ASan: its quarantine
    // holds freed memory back by design.
#ifndef __SANITIZE_ADDRESS__
    CHECK(*std::max_element(mb.begin(), mb.end()) - mb.front() < 8.0);
#endif
}

TEST_CASE("save: a large clip is streamed from the ring, never copied whole") {
    // ~120 MB of footage in the window: each fixture AU carries a 1 MB filler NAL (type 12, which
    // the mux passes through and decoders skip). The save used to copy every AU out of the ring
    // before muxing, so private bytes rose by the clip's size.
    const H264Fixture& fx = StandardFixture();
    SaveRig rig(L"streamed", 256u << 20);
    rig.ctx.buffer_seconds = 10.0;  // the whole feed
    std::vector<uint8_t> au;
    for (uint64_t t = 0; t < 150; ++t) {
        const auto& src = fx.aus[t % fx.aus.size()];
        au = src.annexb;
        const uint8_t filler_hdr[5] = {0, 0, 0, 1, 12};  // nal_unit_type 12: filler data
        au.insert(au.end(), filler_hdr, filler_hdr + 5);
        au.insert(au.end(), 1u << 20, 0xFF);
        au.push_back(0x80);  // rbsp_trailing_bits
        rig.ring.Append(au.data(), au.size(), rig.timeline.Tick(t, fx.fps), t, src.idr);
    }

    std::atomic<bool>   done{false};
    std::atomic<double> peak{0.0};
    double ws = 0, before = 0;
    REQUIRE(GetProcessRssMb(ws, before));
    std::thread sampler([&] {
        while (!done) {
            double w = 0, p = 0;
            if (GetProcessRssMb(w, p) && p > peak) peak = p;
            Sleep(1);
        }
    });
    const bool saved = rig.Save(5.0);
    done = true;
    sampler.join();
    REQUIRE(saved);
    MESSAGE("private MB before the save " << before << ", peak during it " << peak.load());
    CHECK(peak.load() - before < 24.0);
    CHECK(FileSizeMb(rig.SavedPath()) > 100.0);
    CheckDecodesCleanly(rig.SavedPath());
}

// No other test exercises Telemetry::Event with Telemetry::Enabled() true, so a format-string/
// argument mismatch in DoSave's call (variadic, unchecked by the compiler) would only show up on
// the real save path.
TEST_CASE("save: telemetry event carries mux/pin timing and a real output size") {
    const bool was_enabled = Telemetry::Enabled();
    Telemetry::SetEnabled(true);
    struct RestoreEnabled {
        bool was;
        ~RestoreEnabled() { Telemetry::SetEnabled(was); }
    } restore_enabled{was_enabled};

    SaveRig rig(L"telemetry");
    rig.FeedVideo(0, 240);
    REQUIRE(rig.Save(4.0));

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t day[16];
    swprintf_s(day, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    const std::wstring csv_path = Telemetry::Directory() + L"\\events-" + day + L".csv";

    std::ifstream file(csv_path);
    REQUIRE_MESSAGE(file.good(), "could not open " << NarrowUtf8(csv_path));
    std::string line, last_save_line;
    while (std::getline(file, line)) {
        if (line.find(",save,") != std::string::npos) last_save_line = line;
    }
    REQUIRE_MESSAGE(!last_save_line.empty(), "no 'save' event found in " << NarrowUtf8(csv_path));

    CHECK(last_save_line.find("duration_ms=") != std::string::npos);
    CHECK(last_save_line.find("audio_ms=") != std::string::npos);
    CHECK(last_save_line.find("mux_ms=") != std::string::npos);
    CHECK(last_save_line.find("pin_ms=") != std::string::npos);
    CHECK(last_save_line.find("private_mb_delta_mux=") != std::string::npos);

    const size_t output_pos = last_save_line.find("output_mb=");
    REQUIRE(output_pos != std::string::npos);
    // A real value, not the -1 "size unavailable" sentinel: this save wrote a real file that
    // GetFileAttributesExW can read back.
    const double output_mb = std::stod(last_save_line.substr(output_pos + std::strlen("output_mb=")));
    CHECK(output_mb > 0.0);
}

// The extension used to be cut at the last '.' anywhere in the path, so a template without one
// truncated a dotted folder name (C:\Users\john.doe) or a dotted game name.
TEST_CASE("save: only a trailing .mp4 on the file name is replaced") {
    CHECK(WithContainerExtension(L"C:\\Users\\john.doe\\Clips\\Game 2026-09-25", L".mp4") ==
          L"C:\\Users\\john.doe\\Clips\\Game 2026-09-25.mp4");
    CHECK(WithContainerExtension(L"C:\\v\\Some.Game clip", L".mp4") == L"C:\\v\\Some.Game clip.mp4");
    CHECK(WithContainerExtension(L"C:\\v\\old template.MP4", L".mp4") == L"C:\\v\\old template.mp4");
}

TEST_CASE("save: a typed file name loses only the characters Windows rejects") {
    CHECK(SanitizeFileName(L"a:b/c\\d|e?f*g<h>i\"j") == L"a_b_c_d_e_f_g_h_i_j");
    CHECK(SanitizeFileName(L"Valorant 2026-09-25 (1)") == L"Valorant 2026-09-25 (1)");
}

TEST_CASE("save: a hang on the same GPU gives one file that holds the last frame, sound in step") {
    MarkerTimeline markers;
    SaveRig rig(L"held");
    rig.ctx.markers = &markers;
    const size_t tone = rig.AddSource("Game", "game");
    rig.ctx.buffer_seconds = 10.0;
    rig.FeedVideo(0, 180);  // 0..3 s
    // 440 Hz until recording is back at 5.5 s, then 880 Hz.
    for (double t = 0.0; t < 8.0; t += 0.5) {
        rig.FeedTone(tone, t, t + 0.5, {.freq_hz = t < 5.5 ? 440.0 : 880.0});
        rig.Hub().EncodeThrough(rig.timeline.At(t + 0.5 - AudioTrackHub::kLagSeconds));
    }
    rig.FeedSegment(BarrierKind::kInterruption, 5.0, 5.5, 120, 60, SaveRig::Encoder::kSameGpu);  // 5.5..7.5 s
    for (const double at_s : {4.0, 6.5}) {
        Marker m;
        m.qpc = rig.timeline.At(at_s);
        REQUIRE(markers.Add(m, "command line", rig.timeline.At(0)) == MarkerTimeline::AddResult::kAdded);
    }

    const ReplaySaveResult r = rig.SaveFiles(7.5);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 1);
    CHECK(r.path == rig.ctx.out_path);  // no "part"
    CHECK(r.seconds == doctest::Approx(7.5));
    CheckDecodesCleanly(r.path);
    const VideoFrames video = ProbeVideoFrames(r.path);
    CHECK(video.count == 300);
    CHECK(video.last_pts_s - video.first_pts_s == doctest::Approx(7.5 - 1.0 / 60).epsilon(0.002));
    const ProbeInfo info = Probe(r.path);
    CHECK(info.duration_s == doctest::Approx(7.5).epsilon(0.01));
    REQUIRE(info.chapters.size() == 3);  // Start, then one in the break and one after it
    CHECK(info.chapters[1].start_s == doctest::Approx(4.0).epsilon(0.005));
    CHECK(info.chapters[2].start_s == doctest::Approx(6.5).epsilon(0.005));

    const Pcm pcm = DecodeAudio(r.path, 0);
    CHECK(pcm.Seconds() == doctest::Approx(7.5).epsilon(0.02));
    CHECK(ToneAt(pcm, 440.0, 3.5) == doctest::Approx(0.5).epsilon(kToneTolerance));  // over the held frame
    CHECK(ToneAt(pcm, 440.0, 4.95) == doctest::Approx(0.5).epsilon(kToneTolerance));
    CHECK(ToneAt(pcm, 880.0, 5.55) == doctest::Approx(0.5).epsilon(kToneTolerance));
    CHECK(ToneAt(pcm, 440.0, 5.55) < 0.02);
}

TEST_CASE("save: a held break doesn't count towards the second of footage a file needs") {
    SaveRig rig(L"held-short");
    rig.ctx.buffer_seconds = 10.0;
    rig.FeedVideo(0, 24);                                                                       // 0..0.4 s
    rig.FeedSegment(BarrierKind::kInterruption, 5.0, 5.0, 24, 60, SaveRig::Encoder::kSameGpu);  // 5..5.4 s
    CHECK(rig.SaveAt(5.4) == SaveOutcome::kNothingNew);
}

TEST_CASE("save: a short stay on another GPU doesn't split the file around it") {
    SaveRig rig(L"held-around");
    rig.ctx.buffer_seconds = 20.0;
    using enum SaveRig::Encoder;
    rig.FeedVideo(0, 120);                                                          // 0..2 s
    rig.FeedSegment(BarrierKind::kInterruption, 3.0, 3.0, 30, 60, kAnotherGpu);     // 3..3.5 s
    rig.FeedSegment(BarrierKind::kInterruption, 5.0, 5.0, 120, 60, kFirstGpu);      // 5..7 s
    const ReplaySaveResult r = rig.SaveFiles(7.0);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 1);
    CHECK(r.seconds == doctest::Approx(7.0));
    CHECK(ProbeVideoFrames(r.path).count == 240);
}

TEST_CASE("save: a file runs on over every hang until the format changes") {
    SaveRig rig(L"held-twice");
    rig.ctx.buffer_seconds = 20.0;
    using enum SaveRig::Encoder;
    rig.FeedVideo(0, 120);                                                          // 0..2 s
    rig.FeedSegment(BarrierKind::kInterruption, 3.0, 3.0, 30, 60, kSameGpu);        // 3..3.5 s: short, still in
    rig.FeedSegment(BarrierKind::kInterruption, 5.0, 5.0, 120, 60, kSameGpu);       // 5..7 s
    rig.FeedSegment(BarrierKind::kInterruption, 8.0, 8.0, 120, 60, kAnotherGpu);    // 8..10 s
    const ReplaySaveResult r = rig.SaveFiles(10.0);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 2);
    CHECK(r.seconds == doctest::Approx(9.0));
    CHECK(ProbeVideoFrames(r.paths[0]).count == 270);
    CHECK(ProbeVideoFrames(r.paths[1]).count == 120);
    for (const std::wstring& path : r.paths) CheckDecodesCleanly(path);
}

TEST_CASE("save: footage from another GPU after an interruption goes in a second file") {
    SaveRig rig(L"parts");
    const size_t tone = rig.AddSource("Game", "game");
    rig.ctx.buffer_seconds = 10.0;
    rig.FeedVideo(0, 180);  // 0..3 s
    // Encoded as it goes, like the engine's: the hub keeps only kStageSeconds of raw sound.
    for (double t = 0.0; t < 8.0; t += 2.0) {
        rig.FeedTone(tone, t, t + 2.0, {});
        rig.Hub().EncodeThrough(rig.timeline.At(t + 2.0 - AudioTrackHub::kLagSeconds));
    }
    // The fault was noticed at 5 s, 2 s after the last frame; recording is back at 5.5 s, at 30 fps.
    rig.FeedSegment(BarrierKind::kInterruption, 5.0, 5.5, 60, 30);  // 5.5..7.5 s

    const ReplaySaveResult r = rig.SaveFiles(7.5);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 2);
    CHECK(r.paths[0] == TestOutputPath(L"save\\parts part 1.mp4"));
    CHECK(r.paths[1] == TestOutputPath(L"save\\parts part 2.mp4"));
    CHECK(r.path == r.paths[0]);
    CHECK(rig.SavedPath() == r.paths[1]);
    CHECK(r.seconds == doctest::Approx(5.0));
    CHECK(rig.ctx.save_count.load() == 1);

    const double lengths[] = {3.0, 2.0};
    const size_t frames[]  = {180, 60};
    for (size_t i = 0; i < 2; ++i) {
        CAPTURE(i);
        CheckDecodesCleanly(r.paths[i]);
        const VideoFrames video = ProbeVideoFrames(r.paths[i]);
        CHECK(video.count == frames[i]);
        CHECK(video.first_is_key);
        CHECK(Probe(r.paths[i]).duration_s == doctest::Approx(lengths[i]).epsilon(0.03));
        // Its own sound, ending with its picture: not the 2 s until the fault was noticed.
        const Pcm pcm = DecodeAudio(r.paths[i], 0);
        CHECK(ToneAt(pcm, 440.0, 0.5) == doctest::Approx(0.5).epsilon(kToneTolerance));
        CHECK(pcm.Seconds() == doctest::Approx(lengths[i]).epsilon(0.05));
    }
}

TEST_CASE("save: a part under a second is left out and the other keeps the plain name") {
    SaveRig rig(L"short-part");
    rig.ctx.buffer_seconds = 10.0;
    double t_end = 0, seconds = 0;
    SUBCASE("before the interruption") {
        rig.FeedVideo(0, 30);
        rig.FeedSegment(BarrierKind::kInterruption, 2.0, 2.0, 120, 60);
        t_end   = 4.0;
        seconds = 2.0;
    }
    SUBCASE("after it") {
        rig.FeedVideo(0, 180);
        rig.FeedSegment(BarrierKind::kInterruption, 5.0, 5.0, 30, 60);
        t_end   = 5.5;
        seconds = 3.0;
    }
    const ReplaySaveResult r = rig.SaveFiles(t_end);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 1);
    CHECK(r.path == rig.ctx.out_path);
    CHECK(r.seconds == doctest::Approx(seconds));
}

TEST_CASE("save: before the rebuilt encoder's first frame, the sound still ends with the picture") {
    SaveRig rig(L"part-pending");
    const size_t tone = rig.AddSource("Game", "game");
    rig.ctx.buffer_seconds = 10.0;
    rig.FeedVideo(0, 120);  // 0..2 s
    rig.FeedTone(tone, 0.0, 3.5, {});
    rig.FeedSegment(BarrierKind::kInterruption, 3.0, 3.0, 0, 60);
    const ReplaySaveResult r = rig.SaveFiles(3.5);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    REQUIRE(r.paths.size() == 1);
    CHECK(DecodeAudio(r.path, 0).Seconds() == doctest::Approx(2.0).epsilon(0.05));
}

TEST_CASE("save: while recording is down, only footage inside the buffer is saved, its sound ending with it") {
    SaveRig rig(L"down");
    const size_t tone = rig.AddSource("Game", "game");
    const H264Fixture& fx = StandardFixture();
    rig.ctx.buffer_seconds = 10.0;
    // One 2 s GOP: were it shorter than a clip may be, its length alone would rule it out below.
    for (uint64_t t = 0; t < 120; ++t) {
        const auto& au = fx.aus[t % fx.aus.size()];
        rig.ring.Append(au.annexb.data(), au.annexb.size(), rig.timeline.Tick(t, fx.fps), t, t == 0);
    }
    rig.FeedTone(tone, 0.0, 3.5, {});
    const ReplaySaveResult r = rig.SaveFiles(3.5);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    CHECK(r.seconds == doctest::Approx(2.0));
    CHECK(DecodeAudio(r.path, 0).Seconds() == doctest::Approx(2.0).epsilon(0.05));
    CHECK(rig.SaveAt(12.5) == SaveOutcome::kNothingNew);
}

TEST_CASE("save: truncate leaves a newest part too short to write for the next save") {
    SaveRig rig(L"part-truncate");
    rig.ctx.buffer_seconds      = 10.0;
    rig.ctx.save_overlap_policy = "truncate";
    rig.FeedVideo(0, 120);
    rig.FeedSegment(BarrierKind::kInterruption, 3.0, 3.0, 30, 60);  // 3..3.5 s
    ReplaySaveResult r = rig.SaveFiles(3.5);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    CHECK(r.seconds == doctest::Approx(2.0));

    const H264Fixture& fx = StandardFixture();
    for (uint64_t t = 30; t < 120; ++t) {  // on to 5 s
        const auto& au = fx.aus[t % fx.aus.size()];
        rig.ring.Append(au.annexb.data(), au.annexb.size(),
                        rig.timeline.At(3.0) + static_cast<int64_t>(t) * QpcFrequency() / 60, t, au.idr);
    }
    r = rig.SaveFiles(5.0);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    CHECK(r.paths.size() == 1);
    CHECK(r.seconds == doctest::Approx(2.0));  // from 3 s, not from the save at 3.5 s
}

TEST_CASE("save: only footage the save may reach becomes a part") {
    SaveRig rig(L"part-reach");
    rig.ctx.buffer_seconds = 10.0;
    rig.FeedVideo(0, 240);  // 0..4 s
    size_t      files   = 1;
    double      seconds = 2.0;
    BarrierKind kind    = BarrierKind::kInterruption;
    SUBCASE("a stop hides what came before") { kind = BarrierKind::kHard; }
    SUBCASE("the window opens in the gap") { rig.ctx.buffer_seconds = 3.5; }  // from 4.5 s
    SUBCASE("the last truncate save ended in the first part") {
        rig.ring.Truncate(rig.timeline.At(2.0));
        files   = 2;
        seconds = 4.0;
    }
    SUBCASE("Instant Replay came on in the first part") {
        rig.ctx.replay_floor_qpc.store(rig.timeline.At(2.0));
        files   = 2;
        seconds = 4.0;
    }
    rig.FeedSegment(kind, 6.0, 6.0, 120, 60);
    const ReplaySaveResult r = rig.SaveFiles(8.0);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    CHECK(r.paths.size() == files);
    CHECK(r.seconds == doctest::Approx(seconds));
}

TEST_CASE("save: two interruptions give three parts, and a stop ends the reach") {
    SaveRig rig(L"three-parts");
    rig.ctx.buffer_seconds = 20.0;
    BarrierKind first = BarrierKind::kInterruption;
    size_t      files = 3;
    SUBCASE("a hang, then the return to its GPU") {}
    SUBCASE("a stop, then a hang") {
        first = BarrierKind::kHard;
        files = 2;
    }
    rig.FeedVideo(0, 120);
    rig.FeedSegment(first, 3.0, 3.0, 120, 60);
    rig.FeedSegment(BarrierKind::kInterruption, 6.0, 6.0, 120, 60);
    const ReplaySaveResult r = rig.SaveFiles(8.0);
    REQUIRE(r.outcome == SaveOutcome::kSaved);
    CHECK(r.paths.size() == files);
    CHECK(r.seconds == doctest::Approx(2.0 * static_cast<double>(files)));
}

TEST_CASE("save: a part that can't be written keeps the other and cuts nothing") {
    SaveRig rig(L"part-fails");
    rig.ctx.buffer_seconds      = 20.0;
    rig.ctx.save_overlap_policy = "truncate";
    size_t blocked = 0;
    bool   retry   = true;
    SUBCASE("the first") { blocked = 1; }
    SUBCASE("the second") { blocked = 2; }
    SUBCASE("the first, about to leave the buffer") {
        blocked                = 1;
        retry                  = false;
        rig.ctx.buffer_seconds = 10.0;  // its end is 7 s from the window's start
    }
    rig.FeedVideo(0, 120);
    rig.FeedSegment(BarrierKind::kInterruption, 3.0, 3.0, 120, 60);
    // A folder by that name: the file can't be created.
    const auto part = [](size_t n) { return TestOutputPath(L"save\\part-fails part " + std::to_wstring(n) + L".mp4"); };
    std::filesystem::remove(part(blocked));
    std::filesystem::create_directories(part(blocked));

    ReplaySaveResult r = rig.SaveFiles(5.0);
    CHECK(r.outcome == SaveOutcome::kFailed);
    REQUIRE(r.paths.size() == 1);
    CHECK(r.path == part(3 - blocked));
    CheckDecodesCleanly(r.path);
    CHECK(r.parts == 2);
    CHECK(r.retry_helps == retry);
    ReplaySaveResults all{r.outcome, {r}, {}};
    all.can_repeat = true;
    CHECK(PartlySavedOf(all) == PartlySaved{1, 2, false, retry});
    CHECK(std::wstring(SaveResultToast(all)) == L"save_partly");

    std::filesystem::remove(part(blocked));
    r = rig.SaveFiles(5.0);  // the footage is still all there
    CHECK(r.outcome == SaveOutcome::kSaved);
    CHECK(r.paths.size() == 2);
    CHECK(rig.SaveAt(5.0) == SaveOutcome::kNothingNew);  // and now it's cut
}

TEST_CASE("save: parts named by the template don't overwrite an earlier save's") {
    SaveRig rig(L"unused");
    const std::wstring root = TestOutputPath(L"save\\part-names");
    std::filesystem::remove_all(root);
    rig.ctx.out_path       = L"out\\ombra.mp4";
    rig.ctx.output_root    = NarrowUtf8(root);
    rig.ctx.buffer_seconds = 10.0;
    rig.FeedVideo(0, 120);
    rig.FeedSegment(BarrierKind::kInterruption, 3.0, 3.0, 120, 60);
    const ReplaySaveResult a = rig.SaveFiles(5.0), b = rig.SaveFiles(5.0);
    REQUIRE(a.paths.size() == 2);
    REQUIRE(b.paths.size() == 2);
    CHECK(a.paths[0].ends_with(L" part 1.mp4"));
    CHECK(a.paths[1].ends_with(L" part 2.mp4"));
    CHECK(a.paths[0] != b.paths[0]);
    CHECK(a.paths[1] != b.paths[1]);
    for (const auto& path : {a.paths[0], a.paths[1], b.paths[0], b.paths[1]}) CHECK(ProbeVideoFrames(path).count == 120);
}

}  // namespace ombra::test
