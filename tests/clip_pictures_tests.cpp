// Pictures read from a clip's file: the timeline's (strip_thumbs.h) and, on Linux, the thumbnail,
// which on Windows is Explorer's own.
#include <doctest/doctest.h>

#include "support/av1_fixture.h"
#include "support/h264_fixture.h"
#include "support/hevc_fixture.h"
#include "support/test_env.h"

#include "ombra-ui/strip_thumbs.h"
#include "ombra/mux.h"
#include "ombra/paths.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace ombra::test {

using ombra_ui::ClipPicture;
using ombra_ui::ClipPictureReader;
using ombra_ui::StripThumbs;

namespace {

std::wstring H264Clip(const std::wstring& name, MuxPicture picture = {}) {
    const H264Fixture& fx = StandardFixture();
    std::vector<MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    const std::wstring path = TestOutputPath(name);
    REQUIRE(MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus, {}, VideoCodec::H264, picture));
    return path;
}

// Mean difference per colour value.
double Apart(const ClipPicture& a, const ClipPicture& b) {
    REQUIRE(a.bgra.size() == b.bgra.size());
    REQUIRE(!a.bgra.empty());
    double sum = 0;
    for (size_t i = 0; i < a.bgra.size(); ++i) sum += std::abs(a.bgra[i] - b.bgra[i]);
    return sum / static_cast<double>(a.bgra.size());
}

}  // namespace

TEST_CASE("clip pictures: the keyframe before a time, the frame at it, and the size asked for") {
    const std::wstring clip = H264Clip(L"pictures_\u00e9.mp4");
    const std::atomic<bool> stop{false};
    ClipPictureReader reader(clip, 160, 80);
    REQUIRE(reader.IsOpen());
    ClipPicture key, same, at, next;
    REQUIRE(reader.Read(1.1, false, stop, key));
    CHECK(key.w == 160);
    CHECK(key.h == 90);  // covers 160 x 80
    CHECK(key.bgra.size() == size_t{160} * 90 * 4);
    REQUIRE(reader.Read(1.9, false, stop, same));
    CHECK(Apart(key, same) == 0.0);
    REQUIRE(reader.Read(1.95, true, stop, at));
    CHECK(Apart(key, at) > 1.0);
    REQUIRE(reader.Read(2.0, true, stop, at));  // the next keyframe, reached by reading on
    REQUIRE(reader.Read(2.0, false, stop, next));
    CHECK(Apart(at, next) < 0.5);

    // Not from the last keyframe: at 320 x 180 Windows' H.264 decoder loses the frames after it. 640 x 360 and up read on.
    REQUIRE(reader.Read(2.5, false, stop, key));
    CHECK(reader.Read(60.0, true, stop, at));  // past the end: the last frame
    CHECK(Apart(key, at) > 1.0);
    REQUIRE(reader.Read(0.0, false, stop, key));  // and back from there

    const std::atomic<bool> stopped{true};
    CHECK_FALSE(reader.Read(1.0, false, stopped, key));

    ClipPictureReader large(clip, 1920, 1080);
    REQUIRE(large.Read(0.0, false, stop, key));
    CHECK(key.w == 320);  // never enlarged
    CHECK(key.h == 180);
}

TEST_CASE("clip pictures: the timeline's pictures all come, and two on one keyframe differ") {
    const std::wstring clip = H264Clip(L"pictures_strip.mp4");
    StripThumbs strip;
    strip.Load(clip, {0.2, 0.8, 1.5, 3.9}, 160, 90, {0.0, 1.0, 2.0, 3.0});
    std::array<ClipPicture, 4> got;
    // The second comes twice, first as its keyframe.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto whole = [&] { return !got[0].bgra.empty() && !got[1].bgra.empty() && !got[2].bgra.empty() && !got[3].bgra.empty() && Apart(got[0], got[1]) > 1.0; };
    while (!whole() && std::chrono::steady_clock::now() < until) {
        for (size_t i = 0; i < got.size(); ++i) strip.Take(i, got[i]);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(whole());
    CHECK(strip.News());
    strip.Release();
    CHECK_FALSE(strip.Take(0, got[0]));
}

TEST_CASE("clip pictures: a file that is no clip gives none") {
    const std::atomic<bool> stop{false};
    ClipPicture pic;
    CHECK_FALSE(ClipPictureReader(TestOutputPath(L"no_such.mp4"), 160, 90).Read(0.0, false, stop, pic));
    const std::wstring text = TestOutputPath(L"pictures_text.mp4");
    std::ofstream(std::filesystem::path(text), std::ios::binary) << "#EXTM3U\n#EXTINF:1,\nhttp://127.0.0.1:9/a.ts\n";
    CHECK_FALSE(ClipPictureReader(text, 160, 90).Read(0.0, false, stop, pic));
    CHECK(pic.bgra.empty());
}

#ifndef _WIN32
TEST_CASE("clip pictures: a thumbnail of each codec, showing the same picture") {
    ClipPicture h264, hevc, av1;
    REQUIRE(ombra_ui::ClipThumbnail(H264Clip(L"pictures_h264.mp4"), 160, 90, h264));

    const HevcFixture& hx = StandardHevcFixture();
    std::vector<MuxAu> aus;
    for (size_t i = 0; i < hx.aus.size(); ++i) aus.push_back({hx.aus[i].annexb, hx.aus[i].idr, i});
    std::wstring path = TestOutputPath(L"pictures_hevc.mp4");
    REQUIRE(MuxWriteMp4(path, hx.vps_sps_pps, hx.width, hx.height, hx.fps, aus, {}, VideoCodec::HEVC));
    REQUIRE(ombra_ui::ClipThumbnail(path, 160, 90, hevc));

    const Av1Fixture& ax = StandardAv1Fixture();
    aus.clear();
    for (size_t i = 0; i < ax.aus.size(); ++i) aus.push_back({ax.aus[i].obus, ax.aus[i].key, i});
    path = TestOutputPath(L"pictures_av1.mp4");
    REQUIRE(MuxWriteMp4(path, ax.seq_header, ax.width, ax.height, ax.fps, aus, {}, VideoCodec::AV1));
    REQUIRE(ombra_ui::ClipThumbnail(path, 160, 90, av1));

    CHECK(h264.w == 160);
    CHECK(h264.h == 90);
    CHECK(Apart(h264, hevc) < 4.0);
    CHECK(Apart(h264, av1) < 4.0);
}

TEST_CASE("clip pictures: rows the file marks as padding are cut off") {
    ClipPicture whole, cut;
    REQUIRE(ombra_ui::ClipThumbnail(H264Clip(L"pictures_whole.mp4"), 320, 180, whole));
    REQUIRE(ombra_ui::ClipThumbnail(H264Clip(L"pictures_cut.mp4", {320, 170}), 320, 170, cut));
    REQUIRE(cut.w == 320);
    REQUIRE(cut.h == 170);
    whole.bgra.resize(cut.bgra.size());  // the top 170 rows
    CHECK(Apart(whole, cut) < 1.0);
}

TEST_CASE("clip pictures: a damaged stretch gives no picture, not an earlier one") {
    const std::filesystem::path path(H264Clip(L"pictures_damaged.mp4"));
    std::string bytes;
    {
        std::ifstream in(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const size_t mdat = bytes.find("mdat"), moov = bytes.find("moov");
    REQUIRE(mdat != std::string::npos);
    REQUIRE(moov != std::string::npos);
    const size_t end = moov > mdat ? moov - 4 : bytes.size();
    const size_t from = mdat + (end - mdat) / 2;
    std::fill(bytes.begin() + static_cast<std::ptrdiff_t>(from), bytes.begin() + static_cast<std::ptrdiff_t>(end), '\xff');
    std::ofstream(path, std::ios::binary) << bytes;

    const std::atomic<bool> stop{false};
    ClipPictureReader reader(path.wstring(), 160, 90);
    ClipPicture pic;
    CHECK(reader.Read(0.0, false, stop, pic));
    CHECK_FALSE(reader.Read(3.9, true, stop, pic));
    CHECK(pic.bgra.empty());
    CHECK(reader.Read(0.5, false, stop, pic));  // the good part still reads
}
#endif

}  // namespace ombra::test
