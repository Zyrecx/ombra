// The parts a cut keeps and their two clocks (clip_ranges.cpp), and the edit that makes them
// (ClipEdit).
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/clip_edits.h"
#include "ombra/clip_ranges.h"
#include "ombra/clip_save_plan.h"
#include "ombra/files.h"
#include "ombra/paths.h"

#include <filesystem>
#include <fstream>

namespace ombra::test {

namespace {
constexpr double kHalfFrame = 0.5 / 60;
}

TEST_CASE("clip ranges: sorted, kept inside the clip, touching ones merged, slivers dropped") {
    const auto r = CleanRanges({{5.0, 6.0}, {-1.0, 1.0}, {1.0, 2.0}, {3.0, 3.004}, {5.5, 99.0}, {4.0, 4.0}, {4.5, 4.2}}, 8.0, kHalfFrame);
    REQUIRE(r.size() == 2);
    CHECK(r[0].start_s == 0.0);
    CHECK(r[0].end_s == 2.0);
    CHECK(r[1].start_s == 5.0);
    CHECK(r[1].end_s == 8.0);
    CHECK(RangesLength(r) == doctest::Approx(5.0));

    CHECK(CleanRanges({}, 8.0, kHalfFrame).empty());
    CHECK(CleanRanges({{9.0, 10.0}}, 8.0, kHalfFrame).empty());
    // Two slivers side by side are one part long enough to keep.
    CHECK(CleanRanges({{1.0, 1.006}, {1.006, 1.012}}, 8.0, kHalfFrame).size() == 1);
    // A part inside another doesn't shorten it.
    const auto inside = CleanRanges({{1.0, 4.0}, {2.0, 3.0}}, 8.0, kHalfFrame);
    REQUIRE(inside.size() == 1);
    CHECK(inside[0].end_s == 4.0);
}

TEST_CASE("clip ranges: source and output time map onto each other across the joins") {
    const std::vector<ClipRange> r{{1.0, 2.0}, {4.0, 7.0}};
    CHECK(SourceToOutput(r, 0.5) == doctest::Approx(0.0));
    CHECK(SourceToOutput(r, 1.25) == doctest::Approx(0.25));
    CHECK(SourceToOutput(r, 2.0) == doctest::Approx(1.0));  // removed: the join
    CHECK(SourceToOutput(r, 3.0) == doctest::Approx(1.0));
    CHECK(SourceToOutput(r, 4.0) == doctest::Approx(1.0));
    CHECK(SourceToOutput(r, 5.5) == doctest::Approx(2.5));
    CHECK(SourceToOutput(r, 9.0) == doctest::Approx(4.0));

    CHECK(OutputToSource(r, -1.0) == doctest::Approx(1.0));
    CHECK(OutputToSource(r, 0.25) == doctest::Approx(1.25));
    CHECK(OutputToSource(r, 1.0) == doctest::Approx(4.0));
    CHECK(OutputToSource(r, 2.5) == doctest::Approx(5.5));
    CHECK(OutputToSource(r, 99.0) == doctest::Approx(7.0));
    CHECK(OutputToSource({}, 1.0) == 0.0);
}

TEST_CASE("clip edit: splitting changes nothing kept; removing a part does; the last one stays") {
    ClipEdit e{1.0, 9.0, {}};
    CHECK_FALSE(e.SplitAt(1.05, 0.1));  // on the start
    CHECK_FALSE(e.SplitAt(0.5, 0.1));   // outside what is kept
    CHECK_FALSE(e.SplitAt(8.95, 0.1));
    REQUIRE(e.SplitAt(4.0, 0.1));
    CHECK_FALSE(e.SplitAt(4.05, 0.1));
    REQUIRE(e.SplitAt(6.0, 0.1));
    CHECK(e.Parts() == 3);
    CHECK(e.PartAt(3.99) == 0);
    CHECK(e.PartAt(4.0) == 1);
    CHECK(e.Kept(10.0, kHalfFrame).size() == 1);  // plays straight through

    REQUIRE(e.SetRemoved(1, true, 10.0, kHalfFrame));
    CHECK_FALSE(e.SetRemoved(1, true, 10.0, kHalfFrame));
    auto kept = e.Kept(10.0, kHalfFrame);
    REQUIRE(kept.size() == 2);
    CHECK(kept[0].start_s == 1.0);
    CHECK(kept[0].end_s == 4.0);
    CHECK(kept[1].start_s == 6.0);
    CHECK(kept[1].end_s == 9.0);

    // A split inside a removed part leaves both halves removed.
    REQUIRE(e.SplitAt(5.0, 0.1));
    CHECK(e.removed == std::vector<bool>{false, true, true, false});
    REQUIRE(e.SetRemoved(2, false, 10.0, kHalfFrame));
    CHECK(e.Kept(10.0, kHalfFrame)[1].start_s == 5.0);

    // The start moved over a removed part, and what is left can't all go.
    e.in = 5.5;
    CHECK(e.Kept(10.0, kHalfFrame).size() == 1);
    REQUIRE(e.SetRemoved(3, true, 10.0, kHalfFrame));
    CHECK_FALSE(e.SetRemoved(2, true, 10.0, kHalfFrame));
    CHECK_FALSE(e.SetRemoved(9, true, 10.0, kHalfFrame));
}

TEST_CASE("clip edit: cuts are kept on disk; an edit from before cuts loads whole; bad cuts drop alone") {
    const std::wstring clip = TestOutputPath(L"edits_clip.bin");
    std::ofstream(std::filesystem::path(clip), std::ios::binary) << "1234";
    ClipEdit e{0.0, 10.0, {true, false}};
    REQUIRE(e.SplitAt(1.0 / 3.0, 0.1));
    REQUIRE(e.SplitAt(7.0, 0.1));
    REQUIRE(e.SetRemoved(1, true, 10.0, kHalfFrame));
    ClipEdits edits;
    edits.Keep(clip, e);
    ClipEdits again;
    again.Load();
    CHECK(again.Find(clip) == e);

    std::string path;
    for (wchar_t ch : clip) path += ch == L'\\' ? std::string("\\\\") : std::string(1, static_cast<char>(ch));
    for (const char* cuts : {"", R"(,"splits":[5,3],"removed":[false,true,false])", R"(,"splits":[5],"removed":[true])",
                             R"(,"splits":["x"],"removed":[false,true])"}) {
        CAPTURE(cuts);
        std::ofstream(std::filesystem::path(ClipEditsPath()), std::ios::binary | std::ios::trunc)
            << R"({"edits":[{"path":")" << path << R"(","bytes":4,"in":1,"out":2,"tracks":[true])" << cuts << "}]}";
        again.Load();
        CHECK(again.Find(clip) == ClipEdit{1.0, 2.0, {true}});
    }
    RemoveFile(ClipEditsPath());
}

TEST_CASE("clip edit: the clip left open comes back once, for a while, while it exists") {
    const std::wstring clip = TestOutputPath(L"left_\u00e9.bin");
    std::ofstream(std::filesystem::path(clip), std::ios::binary) << "1234";
    constexpr uint64_t kNow = 1800000000000;
    CHECK_FALSE(TakeLeftClip(kNow));
    KeepLeftClip({clip, 12.345678901, 1}, kNow);
    const auto left = TakeLeftClip(kNow + kLeftClipMs);
    REQUIRE(left);
    CHECK(left->path == clip);
    CHECK(left->at_s == 12.345678901);
    CHECK(left->size == 1);
    CHECK_FALSE(TakeLeftClip(kNow));
    KeepLeftClip({clip, 1.0, 0}, kNow);
    CHECK_FALSE(TakeLeftClip(kNow + kLeftClipMs + 1));
    CHECK_FALSE(TakeLeftClip(kNow));  // an old one goes too
    KeepLeftClip({clip, 1.0, 0}, kNow);
    RemoveFile(clip);
    CHECK_FALSE(TakeLeftClip(kNow));
}

TEST_CASE("clip edit: levels are kept apart from on and off, and compare by level") {
    ClipEdit e{0.0, 10.0, {true, false, true}};
    const ClipEdit whole = e;
    CHECK_FALSE(e.LevelsChanged());
    e.SetGain(1, 0.5f);
    CHECK_FALSE(e.LevelsChanged());  // that track is off
    CHECK(e.Heard(1) == 0.0f);
    e.tracks[1] = true;
    CHECK(e.Heard(1) == 0.5f);
    CHECK(e.LevelsChanged());
    CHECK(e.Heard(2) == 1.0f);
    e.SetGain(2, 9.0f);
    CHECK(e.Gain(2) == kMaxTrackGain);
    e.tracks[1] = false;
    e.SetGain(1, 1.0f);
    e.SetGain(2, 1.0f);
    CHECK(e == whole);
}

TEST_CASE("clip edit: a crop stays in the picture, on even pixels and in its shape") {
    CHECK(CropFor(CropShape::Vertical, 1920, 1080) == ClipCrop{CropShape::Vertical, 656, 0, 606, 1080});
    CHECK(CropFor(CropShape::Square, 2560, 1440) == ClipCrop{CropShape::Square, 560, 0, 1440, 1440});
    CHECK(CropFor(CropShape::Free, 1921, 1081) == ClipCrop{CropShape::Free, 0, 0, 1920, 1080});
    CHECK_FALSE(CropFor(CropShape::Original, 1920, 1080).On());
    CHECK_FALSE(CropFor(CropShape::Vertical, 320, 180).On());  // too small to crop
    // Another shape stays where the last one was put.
    ClipCrop right = CropFor(CropShape::Vertical, 1920, 1080);
    right.x = 1314;
    CHECK(CropFor(CropShape::Square, 1920, 1080, right).x == 840);
    CHECK(CropFor(CropShape::Free, 1920, 1080, right) == ClipCrop{CropShape::Free, 1314, 0, 606, 1080});
    for (const ClipCrop c : {ClipCrop{CropShape::Free, 5000, 3, 4001, 7}, ClipCrop{CropShape::Vertical, 1801, 999, 333, 1},
                             ClipCrop{CropShape::Square, 1, 1, 1, 1}, ClipCrop{CropShape::Vertical, 0, 0, 5000, 5000}}) {
        const ClipCrop f = FitCrop(c, 1920, 1080);
        CAPTURE(f.w);
        CAPTURE(f.h);
        CHECK(f.On());
        CHECK((f.x % 2 == 0 && f.y % 2 == 0 && f.w % 2 == 0 && f.h % 2 == 0));
        CHECK((f.x + f.w <= 1920 && f.y + f.h <= 1080));
        CHECK((f.w >= kMinCropPx && f.h >= kMinCropPx));
        CHECK(FitCrop(f, 1920, 1080) == f);
    }
}

TEST_CASE("clip edit: levels and the crop are kept on disk; bad ones drop alone") {
    const std::wstring clip = TestOutputPath(L"edits_levels.bin");
    std::ofstream(std::filesystem::path(clip), std::ios::binary) << "1234";
    ClipEdit e{0.0, 10.0, {true, true}};
    e.SetGain(1, 1.35f);
    e.crop = CropFor(CropShape::Vertical, 1920, 1080);
    ClipEdits edits;
    edits.Keep(clip, e);
    ClipEdits again;
    again.Load();
    CHECK(again.Find(clip) == e);

    std::string path;
    for (wchar_t ch : clip) path += ch == L'\\' ? std::string("\\\\") : std::string(1, static_cast<char>(ch));
    for (const char* bad : {R"(,"gains":"x","crop":[1,2,3])", R"(,"gains":["x"],"crop":[9,0,0,200,200])", R"(,"crop":[1,-2,0,200,200])"}) {
        CAPTURE(bad);
        std::ofstream(std::filesystem::path(ClipEditsPath()), std::ios::binary | std::ios::trunc)
            << R"({"edits":[{"path":")" << path << R"(","bytes":4,"in":1,"out":2,"tracks":[true])" << bad << "}]}";
        again.Load();
        CHECK(again.Find(clip) == ClipEdit{1.0, 2.0, {true}});
    }
    RemoveFile(ClipEditsPath());
}

TEST_CASE("clip edit: dragging the crop moves it whole, or the edges held, inside the picture") {
    const auto drag = [](ClipCrop c, int ex, int ey, double dx, double dy) { return DragCrop(c, ex, ey, dx, dy, 1920, 1080); };
    const auto is = [](const ClipCrop& c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { return c.x == x && c.y == y && c.w == w && c.h == h; };
    const ClipCrop square{CropShape::Square, 400, 200, 600, 600}, free{CropShape::Free, 400, 200, 800, 600};

    CHECK(is(drag(square, 0, 0, 100, -50), 500, 150, 600, 600));
    CHECK(is(drag(square, 0, 0, -9999, 9999), 0, 480, 600, 600));
    CHECK(is(drag(square, 0, 0, 9999, -9999), 1320, 0, 600, 600));

    // A corner keeps the shape and the opposite corner.
    CHECK(is(drag(square, 1, 1, 100, 0), 400, 200, 700, 700));
    CHECK(is(drag(square, -1, -1, -100, 0), 300, 100, 700, 700));
    CHECK(is(drag(square, 1, 1, 9999, 0), 400, 200, 880, 880));     // the bottom is the nearer edge
    CHECK(is(drag(square, -1, -1, -9999, 0), 200, 0, 800, 800));    // the top is
    CHECK(is(drag(square, 1, 1, -9999, -9999), 400, 200, kMinCropPx, kMinCropPx));
    CHECK(drag(square, 1, 0, 100, 0) == square);

    const ClipCrop tall = drag(CropFor(CropShape::Vertical, 1920, 1080), 1, 1, -100, -9999);
    CHECK(tall.w * 16.0 / 9.0 == doctest::Approx(tall.h).epsilon(0.01));

    // Free: each edge alone, never past the other or the picture.
    CHECK(is(drag(free, 1, 0, 100, 77), 400, 200, 900, 600));
    CHECK(is(drag(free, 0, -1, 77, -100), 400, 100, 800, 700));
    CHECK(is(drag(free, -1, 1, -9999, 9999), 0, 200, 1200, 880));
    CHECK(is(drag(free, -1, 0, 9999, 0), 1200 - kMinCropPx, 200, kMinCropPx, 600));

    CHECK_FALSE(drag({}, 1, 1, 10, 10).On());
}

TEST_CASE("clip edit: the size and format last chosen are kept, also with no edits; bad ones are the default") {
    const std::wstring path = ClipEditsPath();
    RemoveFile(path);
    ClipEdits edits;
    edits.Load();
    CHECK(edits.Size() == SizeChoice{});
    edits.SetSize({120, VideoCodec::AV1});
    ClipEdits again;
    again.Load();
    CHECK(again.Size() == SizeChoice{120, VideoCodec::AV1});
    std::ofstream(std::filesystem::path(path), std::ios::trunc) << R"({"size_mb":-3,"size_codec":"vp9"})";
    again.Load();
    CHECK(again.Size() == SizeChoice{});
    RemoveFile(path);
}

TEST_CASE("clip save plan: a size limit sets the rate, then the picture, and says when a clip is too long") {
    const auto plan = [](uint64_t mb, double seconds, VideoCodec codec = VideoCodec::H264, uint32_t source = 50000, double rate = 1.0) {
        return PlanSmallFile(mb * 1000000, seconds, 1920, 1080, 60.0, codec, source, true, rate);
    };
    // Every plan's own arithmetic stays under the limit.
    for (const uint64_t mb : {5, 20, 50, 500})
        for (const double seconds : {5.0, 30.0, 120.0, 600.0}) {
            const SmallFilePlan p = plan(mb, seconds);
            CAPTURE(mb);
            CAPTURE(seconds);
            if (p.fits) CHECK((p.video_kbps + p.audio_kbps) * seconds / 8.0 * 1000.0 < mb * 1e6);
        }
    CHECK(plan(20, 30.0).fits);
    CHECK(plan(20, 30.0).height == 1080);
    CHECK(plan(500, 5.0).video_kbps == 50000);  // never above the clip's own
    const SmallFilePlan low = plan(20, 180.0), av1 = plan(20, 180.0, VideoCodec::AV1);
    CHECK(low.fits);
    CHECK(low.height < 1080);
    CHECK(av1.height == 1080);  // AV1 needs less for the same picture
    CHECK(low.width % 2 == 0);
    CHECK_FALSE(plan(1, 600.0).fits);
    CHECK_FALSE(plan(3, 600.0, VideoCodec::AV1).fits);
    CHECK_FALSE(plan(20, 0.0).fits);

    // Another try at a lower rate may take a smaller picture, but is no reason to give up.
    const SmallFilePlan again = plan(20, 180.0, VideoCodec::H264, 50000, 0.4);
    CHECK(again.fits);
    CHECK(again.video_kbps < low.video_kbps);
    CHECK(again.height < low.height);

    // A clip whose picture hardly changes needs little, whatever its length.
    CHECK(plan(20, 900.0, VideoCodec::H264, 300).fits);
}

TEST_CASE("clip save plan: only what must change is decoded") {
    const std::vector<bool> all{true, true}, one{true, false};
    CHECK_FALSE(AudioDecoded(0, 2, 1, &all, {}));
    CHECK(AudioDecoded(0, 2, 2, &all, {}));                 // a join
    CHECK(AudioDecoded(1, 2, 1, &all, {{1.0f, 0.5f}}));
    CHECK_FALSE(AudioDecoded(0, 2, 1, &all, {{1.0f, 0.5f}}));
    CHECK_FALSE(AudioDecoded(1, 2, 2, &one, {{1.0f, 0.5f}}));  // left out
    CHECK(AudioDecoded(0, 2, 1, &all, {{}, true}));         // mixed into one
    CHECK_FALSE(AudioDecoded(1, 2, 1, &one, {{}, true}));
}

}  // namespace ombra::test
