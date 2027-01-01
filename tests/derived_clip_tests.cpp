// A clip made from another (derived_clip.h): the temporary file, who may still write it, and the name it gets.
#include <doctest/doctest.h>

#include "support/h264_fixture.h"
#include "support/test_env.h"

#include "ombra/clip_file.h"
#include "ombra/derived_clip.h"
#include "ombra/files.h"
#include "ombra/mux.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace ombra::test {

namespace {

using Result = DerivedClip::Result;

void Put(const std::wstring& path, const std::string& bytes) {
    EnsureParentDir(path);
    std::ofstream(std::filesystem::path(path), std::ios::binary) << bytes;
}

const std::string& ClipBytes() {
    static const std::string bytes = [] {
        const std::wstring path = TestOutputPath(L"derived_source.mp4");
        const H264Fixture& fx   = StandardFixture();
        std::vector<MuxAu> aus;
        for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
        REQUIRE(MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }();
    return bytes;
}

// A folder of its own per test, with one clip in it.
std::wstring Source(const std::wstring& folder, const std::wstring& name = L"a.mp4") {
    const std::wstring path = JoinPath(TestOutputPath(folder), name);
    Put(path, ClipBytes());
    return path;
}

std::vector<std::wstring> NamesIn(const std::wstring& folder) {
    std::vector<std::wstring> names;
    for (const auto& e : std::filesystem::directory_iterator(std::filesystem::path(TestOutputPath(folder))))
        names.push_back(PathText(e.path().filename()));
    return names;
}

// The handle Begin gave out.
struct Writer {
    WakeEvent::NativeHandle handle = WakeEvent::kNoHandle;
    ~Writer() { Close(); }
    void Close() {
        if (handle == WakeEvent::kNoHandle) return;
#ifdef _WIN32
        CloseHandle(std::exchange(handle, WakeEvent::kNoHandle));
#else
        close(std::exchange(handle, WakeEvent::kNoHandle));
#endif
    }
    bool Write(const std::string& bytes) {
#ifdef _WIN32
        DiskFile file(handle);
#else
        DiskFile file(reinterpret_cast<void*>(static_cast<intptr_t>(handle)));
#endif
        return file.Write(bytes.data(), bytes.size());
    }
};

}  // namespace

TEST_CASE("derived clip: it gets its name once finished, and the next one the next name") {
    const std::wstring folder = L"derived_named", src = Source(folder);
    for (const wchar_t* expected : {L"a (Blur).mp4", L"a (Blur 2).mp4"}) {
        DerivedClip clip;
        Writer      writer;
        std::string error;
        REQUIRE_MESSAGE(clip.Begin(src, L"Blur", writer.handle, error), error);
        CHECK(clip.Started());
        CHECK(LookAtFile(clip.TempPath()));
        Writer second;
        CHECK_FALSE(clip.Begin(src, L"Blur", second.handle, error));
        CHECK(second.handle == WakeEvent::kNoHandle);

        REQUIRE(writer.Write(ClipBytes()));
        std::wstring path;
        CHECK(clip.Finish(path, error) == Result::kStillOpen);
        CHECK(clip.Started());
        writer.Close();
        REQUIRE_MESSAGE(clip.Finish(path, error) == Result::kDone, error);
        CHECK(path == JoinPath(TestOutputPath(folder), expected));
        CHECK_FALSE(clip.Started());
        ClipInfo info;
        CHECK(ReadClipInfo(path, info));
#ifdef _WIN32
        CHECK((GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_HIDDEN) == 0);
#endif
        clip.Abandon();  // nothing once finished
        CHECK(LookAtFile(path));
    }
    CHECK(NamesIn(folder).size() == 3);
}

TEST_CASE("derived clip: what isn't a clip is deleted, and so is one given up") {
    const std::wstring folder = L"derived_junk", src = Source(folder);
    std::string        error;
    std::wstring       path;
    {
        DerivedClip clip;
        Writer      writer;
        REQUIRE(clip.Begin(src, L"Blur", writer.handle, error));
        REQUIRE(writer.Write("not a clip"));
        writer.Close();
        CHECK(clip.Finish(path, error) == Result::kNotAClip);
        CHECK_FALSE(clip.Started());
        CHECK(NamesIn(folder).size() == 1);
        CHECK(clip.Finish(path, error) == Result::kFailed);
    }
    {
        Writer writer;
        {
            DerivedClip clip;
            REQUIRE(clip.Begin(src, L"Blur", writer.handle, error));
        }
        writer.Close();  // it outlived the run
        CHECK(NamesIn(folder).size() == 1);
    }
    DerivedClip clip;
    Writer      writer;
    CHECK_FALSE(clip.Begin(JoinPath(TestOutputPath(folder), L"gone.mp4"), L"Blur", writer.handle, error));
    CHECK_FALSE(clip.Begin(TestOutputPath(folder), L"Blur", writer.handle, error));
    CHECK(writer.handle == WakeEvent::kNoHandle);
    CHECK(path.empty());
}

TEST_CASE("derived clip: starting one removes what an ended run left, not what another run writes") {
    const std::wstring folder = L"derived_sweep", src = Source(folder);
    const std::wstring left = JoinPath(TestOutputPath(folder), std::wstring(L".a (Blur) 1-0") + kDerivedClipPartExt);
    std::string        error;
    DerivedClip        first;
    Writer             first_writer;
    REQUIRE(first.Begin(src, L"Blur", first_writer.handle, error));
    REQUIRE(first_writer.Write(ClipBytes()));
    first_writer.Close();  // only Ombra holds it now
    Put(left, "half a clip");
    Put(left + L".txt", "someone else's");

    DerivedClip second;
    Writer      second_writer;
    REQUIRE(second.Begin(src, L"Blur", second_writer.handle, error));
    CHECK_FALSE(LookAtFile(left));
    CHECK(LookAtFile(left + L".txt"));
    std::wstring path;
    CHECK_MESSAGE(first.Finish(path, error) == Result::kDone, error);
}

TEST_CASE("derived clip: a program that opened the file by its path counts as writing it") {
    const std::wstring src = Source(L"derived_by_path");
    std::string        error;
    std::wstring       path;
    DerivedClip        clip;
    Writer             writer;
    REQUIRE(clip.Begin(src, L"Blur", writer.handle, error));
    REQUIRE(writer.Write(ClipBytes()));
    writer.Close();
    {
        Writer other;
#ifdef _WIN32
        // Sharing everything: anything less is refused while Ombra holds the file.
        const HANDLE h = CreateFileW(clip.TempPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(h != INVALID_HANDLE_VALUE);
        other.handle = h;
#else
        other.handle = open(NarrowUtf8(clip.TempPath()).c_str(), O_WRONLY | O_CLOEXEC);
        REQUIRE(other.handle >= 0);
#endif
        CHECK(clip.Finish(path, error) == Result::kStillOpen);
    }
    CHECK_MESSAGE(clip.Finish(path, error) == Result::kDone, error);
}

TEST_CASE("derived clip: a name too long with its label is cut") {
#ifdef _WIN32
    // Only the cut: nothing is created, and the whole path is past MAX_PATH.
    const std::wstring made = DerivedClipPath(L"C:\\no_such_folder\\" + std::wstring(250, L'\u30af') + L".mp4", L"Blur");
#else
    const std::wstring src = Source(L"derived_long", std::wstring(80, L'\u30af') + L".mp4");  // 244 bytes
    DerivedClip        clip;
    Writer             writer;
    std::string        error;
    REQUIRE_MESSAGE(clip.Begin(src, L"Blur", writer.handle, error), error);
    REQUIRE(writer.Write(ClipBytes()));
    writer.Close();
    std::wstring made;
    REQUIRE_MESSAGE(clip.Finish(made, error) == Result::kDone, error);
#endif
    const std::wstring name = made.substr(made.find_last_of(kPathSeparators) + 1), end = L" (Blur).mp4";
    CHECK(FileNameLength(name) <= 255);
    CHECK(FileNameLength(name) > 250);
    REQUIRE(name.size() > end.size());
    CHECK(name.substr(name.size() - end.size()) == end);
}

TEST_CASE("derived clip: only a file inside the clips folder is one") {
    const std::wstring root = TestOutputPath(L"derived_root"), inside = Source(L"derived_root", L"b.mp4");
    const std::wstring beside = Source(L"derived_root_other", L"b.mp4");
    CHECK(SamePath(ClipInsideRoot(inside, root), inside));
    CHECK(SamePath(ClipInsideRoot(inside, root + kPathSeparator), inside));
    const std::wstring up = JoinPath(JoinPath(root, L".."), L"derived_root_other");
    CHECK(ClipInsideRoot(JoinPath(up, L"b.mp4"), root).empty());
    CHECK(ClipInsideRoot(beside, root).empty());
    CHECK(ClipInsideRoot(root, root).empty());
    CHECK(ClipInsideRoot(JoinPath(root, L"gone.mp4"), root).empty());
    CHECK(ClipInsideRoot(inside, inside).empty());
    CHECK(ClipInsideRoot(inside, L"").empty());
#ifndef _WIN32
    std::filesystem::create_symlink(NarrowUtf8(beside), NarrowUtf8(JoinPath(root, L"link.mp4")));
    CHECK(ClipInsideRoot(JoinPath(root, L"link.mp4"), root).empty());
    // A link to nothing has the name all the same.
    std::filesystem::create_symlink("nothing", NarrowUtf8(JoinPath(root, L"b (Blur).mp4")));
    CHECK(DerivedClipPath(inside, L"Blur") == JoinPath(root, L"b (Blur 2).mp4"));
#endif
}

#ifndef _WIN32

// What derived_clip_linux.cpp counts on. SIGURG's default is to do nothing; SIGIO's would end this program here.
TEST_CASE("derived clip: whoever wants a leased file is held back, and the holder lives") {
    const std::wstring path = Source(L"derived_lease");
    const int          held = open(NarrowUtf8(path).c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(held >= 0);
    REQUIRE(fcntl(held, F_SETSIG, SIGURG) == 0);
    REQUIRE(fcntl(held, F_SETLEASE, F_RDLCK) == 0);
    errno           = 0;
    const int other = open(NarrowUtf8(path).c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(other < 0);
    CHECK(errno == EWOULDBLOCK);
    if (other >= 0) close(other);
    close(held);
}

TEST_CASE("derived clip: a file put in the temporary one's place is neither taken nor deleted") {
    const std::wstring src = Source(L"derived_swapped");
    std::string        error;
    std::wstring       path;
    DerivedClip        clip;
    Writer             writer;
    REQUIRE(clip.Begin(src, L"Blur", writer.handle, error));
    writer.Close();
    const std::wstring temp = clip.TempPath();
    REQUIRE(RemoveFile(temp));
    Put(temp, ClipBytes());
    CHECK(clip.Finish(path, error) == Result::kFailed);
    CHECK(LookAtFile(temp));
}

#endif

}  // namespace ombra::test
