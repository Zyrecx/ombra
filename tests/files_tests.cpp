// Files as both systems must give them (files.h), and the clip file code on top of them: a clip written, read
// back and trimmed.
#include <doctest/doctest.h>

#include "support/h264_fixture.h"
#include "support/test_env.h"

#include "ombra/clip_file.h"
#include "ombra/files.h"
#include "ombra/last_resort.h"
#include "ombra/mux.h"
#include "ombra/paths.h"
#include "ombra/sent_records.h"
#include "ombra/util.h"

#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace ombra::test {

namespace {

using Mode    = DiskFile::Mode;
using Problem = DiskFile::Problem;

std::string BytesOf(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void Put(const std::wstring& path, const std::string& bytes) {
    EnsureParentDir(path);
    std::ofstream(std::filesystem::path(path), std::ios::binary) << bytes;
}

}  // namespace

TEST_CASE("util: bytes as hex, and random ones of the length asked for") {
    const unsigned char bytes[] = {0x00, 0x0f, 0xa5, 0xff};
    CHECK(HexOf(bytes, sizeof(bytes)) == "000fa5ff");
    const std::string one = RandomHex(16), two = RandomHex(16);
    CHECK(one.size() == 32);
    CHECK(one.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(one != two);
}

TEST_CASE("files: what a file is, and what a missing one says") {
    const std::wstring path = TestOutputPath(L"facts_\u00e9.bin");
    CHECK_FALSE(LookAtFile(path));
    Put(path, "12345");
    const auto facts = LookAtFile(path);
    REQUIRE(facts);
    CHECK(facts->bytes == 5);
    CHECK_FALSE(facts->folder);
    CHECK(static_cast<double>(facts->written_ns / 1000000000) == doctest::Approx(static_cast<double>(std::time(nullptr))).epsilon(1e-7));
    const auto folder = LookAtFile(TestRoot());
    REQUIRE(folder);
    CHECK(folder->folder);
#ifdef _WIN32
    // The oldest time Windows can give: older than every other file, not wrapped round to the newest.
    std::filesystem::last_write_time(path, std::filesystem::file_time_type(std::filesystem::file_time_type::duration(1)));
    const auto oldest = LookAtFile(path);
    REQUIRE(oldest);
    CHECK(oldest->written_ns < 0);
#endif
    CHECK(RemoveFile(path));
    CHECK_FALSE(RemoveFile(path));
    CHECK(LastFileError() != 0);

    CHECK(SamePath(path, path));
    CHECK_FALSE(SamePath(path, TestRoot()));
}

TEST_CASE("files: names read from a folder") {
    const std::wstring dir = TestOutputPath(L"listed"), name = L"Pok\u00e9mon \u30af\u30ea\u30c3\u30d7.mp4";
    Put(JoinPath(dir, name), "1");
#ifdef __linux__
    REQUIRE(std::ofstream(NarrowUtf8(dir) + "/not utf8 \xff.mp4").is_open());
#endif
    size_t found = 0;
    for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(dir))) {
        const std::wstring path = PathText(entry.path());
        if (path == JoinPath(dir, name)) ++found;
        else CHECK_FALSE(LookAtFile(path));
    }
    CHECK(found == 1);
    std::filesystem::remove_all(std::filesystem::path(dir));
}

TEST_CASE("files: written, overwritten in the middle, cut and read back") {
    const std::wstring path = TestOutputPath(L"disk_file.bin");
    Put(path, "an older, longer file");
    {
        DiskFile f(path, Mode::kCreate);
        REQUIRE(f.IsOpen());
        CHECK(f.Size() == 0);
        CHECK(f.Write("0123456789", 10));
        CHECK(f.SeekTo(2));
        CHECK(f.Write("ab", 2));
        CHECK(f.CutTo(6));
        CHECK(f.Write("end", 3));
        CHECK(f.Sync());
        CHECK(f.Size() == 9);
    }
    CHECK(BytesOf(path) == "01ab45end");
    DiskFile f(path, Mode::kUpdate);
    char     got[4] = {};
    CHECK(f.ReadAt(2, got, 3));
    CHECK(std::string(got) == "ab4");
    CHECK_FALSE(f.ReadAt(7, got, 3));  // past the end
}

TEST_CASE("files: a file being written is in use for others, one being read isn't") {
    const std::wstring path = TestOutputPath(L"in_use.bin");
    CHECK(DiskFile(path, Mode::kRead).problem() == Problem::kMissing);
    CHECK(DiskFile(TestOutputPath(L"no_such_folder") + kPathSeparator + L"x", Mode::kCreate).problem() == Problem::kMissing);
    Put(path, "kept");
    {
        const DiskFile writer(path, Mode::kUpdate);
        REQUIRE(writer.IsOpen());
        CHECK(DiskFile(path, Mode::kRead).problem() == Problem::kInUse);
        CHECK(DiskFile(path, Mode::kCreate).problem() == Problem::kInUse);
        CHECK(DiskFile(path, Mode::kUpdate).problem() == Problem::kInUse);
    }
    CHECK(DiskFile(path, Mode::kNew).problem() == Problem::kTaken);
    CHECK(BytesOf(path) == "kept");
    const DiskFile one(path, Mode::kRead), two(path, Mode::kRead);
    CHECK(one.IsOpen());
    CHECK(two.IsOpen());
    CHECK(DiskFile(path, Mode::kUpdate).problem() == Problem::kInUse);
}

TEST_CASE("files: a rename takes the place of the file already there") {
    const std::wstring from = TestOutputPath(L"rename_from.bin"), to = TestOutputPath(L"rename_to.bin");
    for (const bool to_disk : {false, true}) {
        CAPTURE(to_disk);
        Put(from, "new");
        Put(to, "old");
        CHECK(RenameOver(from, to, to_disk));
        CHECK(BytesOf(to) == "new");
        CHECK_FALSE(LookAtFile(from));
        CHECK_FALSE(RenameOver(from, to, to_disk));
        CHECK(BytesOf(to) == "new");
    }
}

TEST_CASE("files: a folder is renamed with what it holds, never over another") {
    const std::wstring from = TestOutputPath(L"move_folder_\u00e9"), to = TestOutputPath(L"move_folder_to");
    for (const std::wstring& dir : {from, to}) std::filesystem::remove_all(std::filesystem::path(dir));
    REQUIRE(MakeNewFolder(from) == FolderMade::kDone);
    Put(JoinPath(from, L"held"), "1");
    REQUIRE(MakeNewFolder(to) == FolderMade::kDone);
    CHECK(RenameNew(from, to) != Renamed::kDone);  // empty
    Put(JoinPath(to, L"kept"), "2");
    CHECK(RenameNew(from, to) != Renamed::kDone);
    CHECK(BytesOf(JoinPath(from, L"held")) == "1");
    CHECK(BytesOf(JoinPath(to, L"kept")) == "2");
    std::filesystem::remove_all(std::filesystem::path(to));
    CHECK(RenameNew(from, to) == Renamed::kDone);
    CHECK(BytesOf(JoinPath(to, L"held")) == "1");
    CHECK_FALSE(LookAtFile(from));
}

TEST_CASE("files: a new folder is made once, in one that exists, and says how much room its disk has") {
    const std::wstring dir = TestOutputPath(L"new_folder_\u00e9"), file = TestOutputPath(L"new_folder_file");
    std::filesystem::remove_all(std::filesystem::path(dir));
    CHECK(MakeNewFolder(JoinPath(dir, L"inside")) == FolderMade::kOther);
    CHECK(MakeNewFolder(dir) == FolderMade::kDone);
    CHECK(MakeNewFolder(dir) == FolderMade::kTaken);
    Put(file, "1");
    CHECK(MakeNewFolder(file) == FolderMade::kTaken);

    const auto room = FreeBytesAt(dir);
    REQUIRE(room);
    CHECK(*room > 0);
    std::filesystem::remove_all(std::filesystem::path(dir));
    CHECK_FALSE(FreeBytesAt(dir));
}

TEST_CASE("files: only an empty folder is removed as one") {
    const std::wstring dir = TestOutputPath(L"empty_folder_\u00e9"), file = JoinPath(dir, L"kept");
    std::filesystem::remove_all(std::filesystem::path(dir));
    REQUIRE(MakeNewFolder(dir) == FolderMade::kDone);
    Put(file, "1");
    CHECK_FALSE(RemoveEmptyFolder(file));
    CHECK_FALSE(RemoveEmptyFolder(dir));
    CHECK(LookAtFile(file));
    CHECK(RemoveFile(file));
    CHECK(RemoveEmptyFolder(dir));
    CHECK_FALSE(LookAtFile(dir));
}

TEST_CASE("last resort: a folder used once is listed once") {
    const std::wstring dir = TestOutputPath(L"last_\u00e9");
    RememberLastResortDir(dir);
    RememberLastResortDir(dir);
    size_t listed = 0;
    for (const std::wstring& known : UsedLastResortDirs()) listed += known == dir;
    CHECK(listed == 1);
    CHECK(RefusalFromName(RefusalName(FolderRefusal::kReadOnly)) == FolderRefusal::kReadOnly);
}

TEST_CASE("sent records: the texts in the folder, nothing else in it") {
    const std::wstring dir = JoinPath(Instance().data_dir, L"sent_reports");
    const std::wstring text = JoinPath(dir, L"files-one.txt"), other = JoinPath(dir, L"files-other.bin"),
                       folder = JoinPath(dir, L"files-folder.txt");
    Put(text, "hello");
    Put(other, "no");
    std::filesystem::create_directories(std::filesystem::path(folder));
    size_t texts = 0;
    for (const sent_records::Record& r : sent_records::List()) {  // other tests leave theirs here
        CHECK(r.path != other);
        CHECK(r.path != folder);
        if (r.path != text) continue;
        ++texts;
        CHECK(static_cast<double>(r.written) == doctest::Approx(static_cast<double>(std::time(nullptr))).epsilon(1e-7));
    }
    CHECK(texts == 1);
    for (const std::wstring& path : {text, other, folder}) std::filesystem::remove(std::filesystem::path(path));
}

TEST_CASE("clip file: a clip written, read back and trimmed at its keyframe") {
    const H264Fixture& fx = StandardFixture();
    std::vector<MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    const std::wstring clip = TestOutputPath(L"round_\u00e9.mp4"), cut = TestOutputPath(L"round_cut.mp4");
    REQUIRE(MuxWriteMp4(clip, fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    ClipInfo    info;
    std::string error;
    REQUIRE_MESSAGE(ReadClipInfo(clip, info, &error), error);
    CHECK(info.duration_s == doctest::Approx(4.0));

    Put(cut, "what the trim replaces");
    const TrimResult r = TrimClip(clip, cut, 1.5, 3.0);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.start_s == doctest::Approx(1.0));
    CHECK(r.end_s == doctest::Approx(3.0));
    REQUIRE(ReadClipInfo(cut, info, &error));
    CHECK(info.duration_s == doctest::Approx(2.0));

    {
        const DiskFile writer(clip, Mode::kUpdate);
        CHECK_FALSE(ReadClipInfo(clip, info, &error));
    }
    CHECK_FALSE(MuxWriteMp4(TestOutputPath(L"no_such_folder") + kPathSeparator + L"x.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));
}

TEST_CASE("files: a name is cut to what the disk takes, never through a character") {
    CHECK(FitFileName(L"clip", 20) == L"clip");
    CHECK(FitFileName(std::wstring(255, L'a'), 0).size() == 255);
    CHECK(FitFileName(std::wstring(300, L'a'), 20).size() == 235);

    const std::wstring character = L"\U0001F3AE";  // two units on Windows, four bytes on Linux
    std::wstring       name      = L"x";
    while (name.size() < 600) name += character;
    const std::wstring cut = FitFileName(name, 20);
    REQUIRE(cut.size() > 1);
    CHECK((cut.size() - 1) % character.size() == 0);
    CHECK(name.starts_with(cut));

#ifndef _WIN32  // there the whole path is limited to 260 characters, which such a name passes by itself
    const std::wstring path = TestOutputPath(FitFileName(name, 4)) + L".mp4";
    Put(path, "x");
    CHECK(LookAtFile(path));
#endif
}

}  // namespace ombra::test
