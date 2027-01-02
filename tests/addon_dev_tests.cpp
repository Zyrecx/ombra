// A developer's add-on folders (addon_dev.h): the links kept, and the copy an add-on runs or installs from.
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/addon_dev.h"
#include "ombra/addon_dev_platform.h"
#include "ombra/paths.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

using Source = AddonFolderSource;

void Put(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

std::string TextOf(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A folder to copy, a slot, and a folder outside both, empty before and gone after.
struct Folders {
    fs::path root, src, slot, out;
    std::string error;
    explicit Folders(const std::wstring& name) : root(TestOutputPath(name)), src(root / "src"), slot(root / "slot"), out(root / "out") {
        Clear();
        fs::create_directories(src);
        fs::create_directories(out);
    }
    ~Folders() { Clear(); }
    void Clear() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    bool Copy(Source source) { return CopyAddonFolder(src.wstring(), slot.wstring(), source, error); }
};

// False on a Windows without Developer Mode, which doesn't let a test make one.
bool LinkFile(const fs::path& to, const fs::path& link) {
    std::error_code ec;
    fs::create_symlink(to, link, ec);
    if (ec) MESSAGE("file symlinks need Developer Mode here: a linked file isn't checked");
    return !ec;
}

void LinkFolder(const fs::path& to, const fs::path& link) {
#ifdef _WIN32
    // A junction: no privilege needed, unlike a symlink.
    std::wstring        cmd = L"cmd.exe /c mklink /J \"" + link.wstring() + L"\" \"" + to.wstring() + L"\"";
    STARTUPINFOW        si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
    WaitForSingleObject(pi.hProcess, 10000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#else
    fs::create_directory_symlink(to, link);
#endif
    REQUIRE(fs::is_directory(link));
}

constexpr const char* kRefused = " is a link to something else: an add-on's folder can only hold its own files";

}  // namespace

TEST_CASE("addon folders: the links are kept as they were saved") {
    std::error_code ec;
    fs::remove_all(AddonDevRoot(), ec);
    CHECK(LoadAddonDevLinks().empty());
    const std::wstring folder = TestOutputPath(L"dev \u00e9\u65e5");
    REQUIRE(SaveAddonDevLinks({{"first", folder}, {"second", L"x"}}));
    REQUIRE(SaveAddonDevLinks({{"first", folder}}));  // over the last ones
    const std::vector<AddonDevLink> links = LoadAddonDevLinks();
    REQUIRE(links.size() == 1);
    CHECK(links[0].id == "first");
    CHECK(links[0].folder == folder);
    CHECK(fs::path(AddonDevSlot("first")).parent_path().parent_path() == fs::path(AddonDevRoot()));
    fs::remove_all(AddonDevRoot(), ec);
}

TEST_CASE("addon folders: a developer's copy follows a linked file, skips a linked folder and clears the last one") {
    Folders f(L"copy_links");
    Put(f.src / "sub" / "plain.txt", "plain");
    Put(f.out / "entry.txt", "linked file");
    Put(f.out / "deep" / "x.txt", "outside");
    const bool file_link = LinkFile(f.out / "entry.txt", f.src / "entry.txt");
    LinkFolder(f.out / "deep", f.src / "outside");

    // A last run's copy with something the new one doesn't have.
    for (int i = 0; i < 50; ++i) Put(f.slot / ("stale" + std::to_string(i) + ".dll"), "old");
    REQUIRE_MESSAGE(f.Copy(Source::kDeveloper), f.error);
    CHECK(TextOf(f.slot / "sub" / "plain.txt") == "plain");
    CHECK_FALSE(fs::exists(f.slot / "stale0.dll"));
    CHECK(std::distance(fs::directory_iterator(f.slot), fs::directory_iterator()) == (file_link ? 2 : 1));
    CHECK_FALSE(fs::exists(f.slot / "outside"));
    if (file_link) {
        CHECK_FALSE(fs::is_symlink(f.slot / "entry.txt"));
        CHECK(TextOf(f.slot / "entry.txt") == "linked file");
        fs::remove(f.out / "entry.txt");  // a link to nothing fails the copy, naming it
        CHECK_FALSE(f.Copy(Source::kDeveloper));
        CHECK(f.error == "entry.txt is a link to a file that can't be found");
        CHECK(fs::exists(f.slot / "sub" / "plain.txt"));  // and leaves the last one
    }
    fs::remove(f.src / "outside");  // the link, not what it points to
    CHECK(fs::exists(f.out / "deep" / "x.txt"));
}

TEST_CASE("addon folders: an install takes no link of any kind") {
    Folders f(L"copy_install");
    Put(f.src / "sub" / "plain.txt", "plain");
    Put(f.out / "secret.txt", "outside");
    REQUIRE_MESSAGE(f.Copy(Source::kInstall), f.error);
    CHECK(TextOf(f.slot / "sub" / "plain.txt") == "plain");

    LinkFolder(f.out, f.src / "folder");
    CHECK_FALSE(f.Copy(Source::kInstall));
    CHECK(f.error == std::string("folder") + kRefused);
    fs::remove(f.src / "folder");

    fs::create_hard_link(f.out / "secret.txt", f.src / "sub" / "hard.txt");
    CHECK_FALSE(f.Copy(Source::kInstall));
    CHECK(f.error == (fs::path("sub") / "hard.txt").string() + kRefused);
    fs::remove(f.src / "sub" / "hard.txt");

    if (LinkFile(f.out / "secret.txt", f.src / "file.txt")) {
        CHECK_FALSE(f.Copy(Source::kInstall));
        CHECK(f.error == std::string("file.txt") + kRefused);
    }
}

TEST_CASE("addon folders: a link that takes a file's place after the listing fails an install") {
    Folders f(L"copy_swapped");
    Put(f.src / "sub" / "a.txt", "its own");
    Put(f.out / "a.txt", "outside");
    fs::create_directories(f.slot);
    std::vector<addon_dev_detail::CopyItem> items;
    uint64_t                                bytes = 0;
    REQUIRE(addon_dev_detail::ListFolder(f.src.wstring(), Source::kInstall, items, bytes, f.error));
    CHECK(items.size() == 2);
    CHECK(bytes == 7);
    const auto copy = [&] {
        return addon_dev_detail::CopyItems(f.src.wstring(), f.slot.wstring(), Source::kInstall, items, f.error);
    };
    REQUIRE_MESSAGE(copy(), f.error);
    CHECK(TextOf(f.slot / "sub" / "a.txt") == "its own");
    const auto refused = [&](const char* what) {
        CAPTURE(what);
        fs::remove_all(f.slot / "sub");
        CHECK_FALSE(copy());
        CHECK_FALSE(fs::exists(f.slot / "sub" / "a.txt"));
    };
    const std::string file = (fs::path("sub") / "a.txt").string();

#ifdef _WIN32  // Linux counts while it copies: this would write 512 MB first
    fs::resize_file(f.src / "sub" / "a.txt", kAddonDevCopyMaxBytes + 1);
    fs::remove_all(f.slot / "sub");
    CHECK_FALSE(copy());
    CHECK(f.error == "the add-on's folder holds more than 4096 files or 512 MB");
#endif

    fs::remove(f.src / "sub" / "a.txt");
    fs::create_hard_link(f.out / "a.txt", f.src / "sub" / "a.txt");
    refused("a hard link");
    CHECK(f.error == file + kRefused);

    fs::remove(f.src / "sub" / "a.txt");
    if (LinkFile(f.out / "a.txt", f.src / "sub" / "a.txt")) {
        refused("a linked file");
        CHECK(f.error == file + kRefused);
    }

    fs::remove_all(f.src / "sub");
    LinkFolder(f.out, f.src / "sub");
    refused("a linked folder");
    fs::remove(f.src / "sub");  // the link, not what it points to
}

#ifdef _WIN32
TEST_CASE("addon folders: an install from a drive's own root takes its files for its own") {
    Folders f(L"copy_root");
    Put(f.src / "a.txt", "its own");
    // The real path: the folder for temporary files may have a short name on the way.
    const fs::path                          file = fs::canonical(f.src / "a.txt");
    std::vector<addon_dev_detail::CopyItem> items;
    fs::path                                below;
    for (const fs::path& part : file.relative_path().parent_path()) items.push_back({(below /= part).wstring(), true});
    items.push_back({file.relative_path().wstring(), false});
    fs::create_directories(f.slot);
    const bool copied =
        addon_dev_detail::CopyItems(file.root_path().wstring(), f.slot.wstring(), Source::kInstall, items, f.error);
    CHECK_MESSAGE(copied, f.error);
    CHECK(TextOf(f.slot / file.relative_path()) == "its own");
}
#endif

TEST_CASE("addon folders: too big a folder is refused before the last copy goes") {
    Folders f(L"copy_big");
    Put(f.slot / "last.txt", "last");
    Put(f.src / "big.bin", "");
    fs::resize_file(f.src / "big.bin", kAddonDevCopyMaxBytes + 1);
    CHECK_FALSE(f.Copy(Source::kDeveloper));
    CHECK(f.error == "the add-on's folder holds more than 4096 files or 512 MB: link the folder your build outputs the add-on to");
    CHECK_FALSE(f.Copy(Source::kInstall));
    CHECK(f.error == "the add-on's folder holds more than 4096 files or 512 MB");
    CHECK(TextOf(f.slot / "last.txt") == "last");
}

#ifndef _WIN32
TEST_CASE("addon folders: a program stays one, and a folder's own permissions don't come along") {
    Folders f(L"copy_modes");
    Put(f.src / "sub" / "run", "#!/bin/sh\n");
    Put(f.src / "note.txt", "note");
    fs::permissions(f.src / "sub" / "run", fs::perms(04755));
    fs::permissions(f.src / "note.txt", fs::perms(0600));
    fs::permissions(f.src / "sub", fs::perms(0555));
    const bool first = f.Copy(Source::kInstall), second = first && f.Copy(Source::kInstall);  // over its own copy
    fs::permissions(f.src / "sub", fs::perms(0755));
    REQUIRE_MESSAGE(second, f.error);
    const fs::perms run = fs::status(f.slot / "sub" / "run").permissions();
    CHECK((run & fs::perms::owner_exec) != fs::perms::none);
    CHECK((run & fs::perms::set_uid) == fs::perms::none);
    CHECK((fs::status(f.slot / "note.txt").permissions() & fs::perms::owner_exec) == fs::perms::none);
}

// Opening a pipe nobody writes to would wait forever.
TEST_CASE("addon folders: a pipe is left out, also behind a link or in a file's place") {
    Folders f(L"copy_pipe");
    Put(f.src / "a.txt", "a");
    REQUIRE(mkfifo((f.src / "pipe").c_str(), 0600) == 0);
    REQUIRE_MESSAGE(f.Copy(Source::kInstall), f.error);
    CHECK(std::distance(fs::directory_iterator(f.slot), fs::directory_iterator()) == 1);
    fs::create_symlink(f.src / "pipe", f.src / "linked");
    REQUIRE_MESSAGE(f.Copy(Source::kDeveloper), f.error);
    CHECK(std::distance(fs::directory_iterator(f.slot), fs::directory_iterator()) == 1);

    fs::remove(f.slot / "a.txt");
    fs::remove(f.src / "a.txt");
    REQUIRE(mkfifo((f.src / "a.txt").c_str(), 0600) == 0);
    for (const Source source : {Source::kDeveloper, Source::kInstall}) {
        CHECK_FALSE(addon_dev_detail::CopyItems(f.src.wstring(), f.slot.wstring(), source, {{"a.txt", false}}, f.error));
        CHECK(f.error == "couldn't copy a.txt");
    }
}

TEST_CASE("addon folders: a folder that became a link after the listing isn't read through") {
    Folders f(L"copy_swapped_folder");
    Put(f.src / "sub" / "a.txt", "its own");
    Put(f.out / "a.txt", "outside");
    for (const Source source : {Source::kDeveloper, Source::kInstall}) {
        fs::remove_all(f.slot);
        fs::create_directories(f.slot);
        fs::remove_all(f.src);
        Put(f.src / "sub" / "a.txt", "its own");
        std::vector<addon_dev_detail::CopyItem> items;
        uint64_t                                bytes = 0;
        REQUIRE(addon_dev_detail::ListFolder(f.src.wstring(), source, items, bytes, f.error));
        fs::remove_all(f.src / "sub");
        LinkFolder(f.out, f.src / "sub");
        CHECK_FALSE(addon_dev_detail::CopyItems(f.src.wstring(), f.slot.wstring(), source, items, f.error));
        CHECK(f.error == "couldn't copy sub/a.txt");
        CHECK_FALSE(fs::exists(f.slot / "sub" / "a.txt"));
    }
}

TEST_CASE("addon folders: a name that isn't UTF-8 is copied as it is") {
    Folders        f(L"copy_bytes");
    const fs::path name = fs::path("caf\xe9") / "\xff.txt";
    Put(f.src / name, "bytes");
    REQUIRE_MESSAGE(f.Copy(Source::kInstall), f.error);
    CHECK(TextOf(f.slot / name) == "bytes");
}
#endif

}  // namespace ombra::test
