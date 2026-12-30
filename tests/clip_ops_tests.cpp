// What the Clips screen does to a clip's file (clip_ops.h): replacing, renaming, the busy lock, the trash.
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/clip_ops.h"
#include "ombra/files.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

#ifdef __linux__
#include "ombra/clip_ops_platform.h"

#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace ombra::test {

namespace {

std::string BytesOf(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::wstring Put(const std::wstring& name, const std::string& bytes) {
    const std::wstring path = JoinPath(TestOutputPath(L"clip_ops"), name);
    EnsureParentDir(path);
    std::ofstream(std::filesystem::path(path), std::ios::binary) << bytes;
    return path;
}

}  // namespace

TEST_CASE("clip ops: replace keeps the original's name and time") {
    const std::wstring src = Put(L"ops_src.mp4", "original"), edited = Put(L"ops_src (trim).mp4", "edited");
    std::filesystem::last_write_time(std::filesystem::path(src),
                                     std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 30));
    const auto before = LookAtFile(src);
    REQUIRE(before);

    // An isolated instance (this test run) deletes instead of using the Recycle Bin.
    REQUIRE(ReplaceWithEdited(src, edited));
    CHECK_FALSE(LookAtFile(edited));
    CHECK(BytesOf(src) == "edited");
    const auto after = LookAtFile(src);
    REQUIRE(after);
    CHECK(after->written_ns == before->written_ns);

    {
        const DiskFile writer(src, DiskFile::Mode::kUpdate);
        CHECK_FALSE(RecycleClip(src));
        CHECK(LookAtFile(src));
    }

    // Nothing to put in the bin: the edit stays as it is.
    const std::wstring gone = JoinPath(TestOutputPath(L"clip_ops"), L"gone.mp4");
    CHECK_FALSE(ReplaceWithEdited(gone, src));
    CHECK(BytesOf(src) == "edited");
}

TEST_CASE("clip ops: the busy lock is seen by path, until its last holder goes") {
    const std::wstring clip = Put(L"busy_\u00e9.mp4", "1"), other = Put(L"busy_other.mp4", "2");
    CHECK_FALSE(ClipBusy(clip));
    {
        auto first = std::make_unique<ClipBusyLock>(clip);
        CHECK(first->Alone());
        CHECK(ClipBusy(clip));
        CHECK_FALSE(ClipBusy(other));
        // Another spelling of the same path is the same clip.
        const std::filesystem::path path(clip);
        CHECK(ClipBusy((path.parent_path() / L"." / path.filename()).wstring()));
        CHECK(ClipBusy((path.parent_path() / L".." / L"clip_ops" / path.filename()).wstring()));
        CHECK(ClipBusy((path.parent_path() / L"BUSY_\u00c9.MP4").wstring()));
        const ClipBusyLock second(clip);
        CHECK_FALSE(second.Alone());
        first.reset();
        CHECK(ClipBusy(clip));
        CHECK_FALSE(ClipBusyLock(clip).Alone());
        CHECK(ClipBusy(clip));
    }
    CHECK_FALSE(ClipBusy(clip));
    CHECK(ClipBusyLock(clip).Alone());
}

TEST_CASE("clip ops: a rename stays in its folder, keeps the extension and never takes another file's name") {
    const std::wstring src = Put(L"rename_src.mp4", "clip"), other = Put(L"rename_other.mp4", "other");
    const std::wstring dir = src.substr(0, src.find_last_of(kPathSeparator) + 1);
    std::wstring why;
    auto refused = [&](const std::wstring& name) {
        why.clear();
        return ClipRenameTarget(src, name, &why).empty() && !why.empty();
    };

    CHECK(ClipRenameTarget(src, L"Ace clutch") == dir + L"Ace clutch.mp4");
    // Explorer's trims, and a typed extension isn't doubled.
    CHECK(ClipRenameTarget(src, L"  Ace clutch. ") == dir + L"Ace clutch.mp4");
    CHECK(ClipRenameTarget(src, L"Ace clutch.MP4") == dir + L"Ace clutch.mp4");
    CHECK(ClipRenameTarget(src, L".hidden") == dir + L".hidden.mp4");
    CHECK(ClipRenameTarget(src, L"rename_src") == src);         // unchanged
    CHECK(ClipRenameTarget(src, L"RENAME_SRC") == dir + L"RENAME_SRC.mp4");  // case alone is a rename

    CHECK(refused(L""));
    CHECK(refused(L"  . "));
    CHECK(refused(L".mp4"));
    CHECK(why == L"Type a name");
    CHECK(refused(L"a/b"));
    CHECK(refused(L"a\\b"));
    CHECK(refused(L"what?"));
    CHECK(refused(L"tab\there"));
    CHECK(refused(L"con"));
    CHECK(why == L"Windows keeps that name for itself");
    CHECK(refused(L"LPT1.backup"));
    CHECK(refused(L"COM\u00b9"));
    CHECK_FALSE(refused(L"console"));
    CHECK_FALSE(refused(L"COM10"));
    CHECK(refused(std::wstring(256, L'a')));
    CHECK(why == L"That name is too long");
    CHECK(refused(L"rename_other"));
    CHECK(why == L"Another file has that name");
#ifdef _WIN32
    CHECK(refused(L"RENAME_OTHER"));
    CHECK(why == L"Another file has that name");
#else
    CHECK(refused(std::wstring(130, L'\u0416')));  // 260 bytes
    CHECK(why == L"That name is too long");
    const std::wstring slashed = dir + L"back\\slash.mp4";
    CHECK(ClipRenameTarget(slashed, L"new") == dir + L"new.mp4");
#endif

    // The move itself: never over a file, even one that appeared after the check.
    const std::wstring target = ClipRenameTarget(src, L"rename_new");
    REQUIRE(RenameClip(src, target));
    CHECK_FALSE(LookAtFile(src));
    CHECK(BytesOf(target) == "clip");
    CHECK_FALSE(RenameClip(target, other, &why));
    CHECK(why == L"Another file has that name");
    CHECK(BytesOf(target) == "clip");
    CHECK(BytesOf(other) == "other");
    {
        const DiskFile writer(target, DiskFile::Mode::kUpdate);
        CHECK_FALSE(RenameClip(target, src, &why));
        CHECK(why == L"The clip is in use");
    }
    CHECK_FALSE(RenameClip(src, dir + L"from_nothing.mp4", &why));
    CHECK(why == L"Couldn't rename the clip");

    const std::wstring upper = ClipRenameTarget(target, L"RENAME_NEW");
    REQUIRE(RenameClip(target, upper));
    size_t found = 0;
    for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(dir)))
        found += PathText(entry.path().filename()) == L"RENAME_NEW.mp4";
    CHECK(found == 1);
    RemoveFile(upper);
    RemoveFile(other);
}

#ifdef __linux__

// GLib reads HOME and XDG_DATA_HOME once per process, so the trash is tried in one of its own, with a home inside
// the test's folder: started by the case below, never the user's own trash.
TEST_CASE("clip ops: child of the trash test" * doctest::skip()) {
    const char* home = std::getenv("OMBRA_TEST_TRASH_HOME");
    if (!home) return;  // --no-skip on the whole suite
    REQUIRE(std::string(std::getenv("HOME")) == home);
    const std::wstring dir  = WideFromUtf8(home);
    const std::wstring clip = JoinPath(dir, L"Pok\u00e9mon 50%.mp4");
    std::ofstream(NarrowUtf8(clip)) << "clip";
    {
        const DiskFile writer(clip, DiskFile::Mode::kUpdate);
        CHECK_FALSE(clip_ops_detail::MoveToBin(clip, nullptr));
        CHECK(LookAtFile(clip));
    }
    CHECK(clip_ops_detail::MoveToBin(clip, nullptr));
    CHECK_FALSE(LookAtFile(clip));
    CHECK(BytesOf(JoinPath(dir, L"data/Trash/files/Pok\u00e9mon 50%.mp4")) == "clip");
    CHECK(BytesOf(JoinPath(dir, L"data/Trash/info/Pok\u00e9mon 50%.mp4.trashinfo")).find("Path=") != std::string::npos);

    // No trash there: refused, never deleted.
    if (const std::string shm = "/dev/shm/ombra-trash-test-" + std::to_string(getpid()); std::ofstream(shm) << "kept") {
        CHECK_FALSE(clip_ops_detail::MoveToBin(WideFromUtf8(shm), nullptr));
        CHECK(BytesOf(WideFromUtf8(shm)) == "kept");
        unlink(shm.c_str());
    }
    std::ofstream(std::string(home) + "/ran") << "1";
}

TEST_CASE("clip ops: a clip goes to the trash, and stays where there is none") {
    const std::string home = NarrowUtf8(TestOutputPath(L"trash_home"));
    std::filesystem::create_directories(home);
    const std::string program = std::filesystem::read_symlink("/proc/self/exe").string();
    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        setenv("HOME", home.c_str(), 1);
        setenv("XDG_DATA_HOME", (home + "/data").c_str(), 1);
        setenv("OMBRA_TEST_TRASH_HOME", home.c_str(), 1);
        execl(program.c_str(), program.c_str(), "--no-skip", "-tc=clip ops: child of the trash test", static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(std::filesystem::exists(home + "/ran"));  // a filter that matches nothing exits with 0 too
}

#endif

}  // namespace ombra::test
