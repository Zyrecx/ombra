// Why a folder refused a file on Linux (last_resort_linux.cpp), as a toast says it.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/last_resort.h"
#include "ombra/util.h"

#include <cerrno>
#include <filesystem>
#include <fstream>

#include <unistd.h>

namespace ombra::test {

TEST_CASE("last resort: each error of a folder gives its reason") {
    const auto of = [](int error) {
        FolderCheck check;
        check.refusal = "not_writable";
        check.error   = error;
        return RefusalOf(check);
    };
    CHECK(of(ENOSPC) == FolderRefusal::kFull);
    CHECK(of(EDQUOT) == FolderRefusal::kFull);
    CHECK(of(EROFS) == FolderRefusal::kReadOnly);
    CHECK(of(ENODEV) == FolderRefusal::kMissing);
    CHECK(of(ESTALE) == FolderRefusal::kMissing);
    CHECK(of(EACCES) == FolderRefusal::kBlocked);
    FolderCheck full;
    full.refusal = "full";
    CHECK(RefusalOf(full) == FolderRefusal::kFull);
}

TEST_CASE("last resort: a drive that isn't mounted is missing, a closed folder is blocked") {
    if (geteuid() == 0) return;  // root may create it
    const FolderCheck missing = CheckFolder(L"/mnt/ombra-test-no-such-drive/Clips/clip.mp4", 1);
    REQUIRE(missing.refusal == "no_folder");
    CHECK(RefusalOf(missing) == FolderRefusal::kMissing);

    const std::filesystem::path closed(TestOutputPath(L"last-resort-closed"));
    std::filesystem::create_directories(closed);
    std::filesystem::permissions(closed, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    const FolderCheck blocked = CheckFolder(WideFromUtf8(closed.string()) + L"/Clips/clip.mp4", 1);
    std::filesystem::permissions(closed, std::filesystem::perms::owner_all);
    REQUIRE(blocked.refusal == "no_folder");
    CHECK(RefusalOf(blocked) == FolderRefusal::kBlocked);
}

TEST_CASE("last resort: a link to a folder that is gone is missing") {
    const std::filesystem::path link(TestOutputPath(L"last-resort-link"));
    std::filesystem::remove(link);
    std::filesystem::create_directory_symlink(TestOutputPath(L"last-resort-unplugged"), link);
    const FolderCheck check = CheckFolder(WideFromUtf8(link.string()) + L"/clip.mp4", 1);
    REQUIRE(check.refusal == "no_folder");
    CHECK(check.error == ENOENT);
    CHECK(RefusalOf(check) == FolderRefusal::kMissing);
}

TEST_CASE("last resort: a folder that is really a file is blocked, with no more to say about its drive") {
    const std::wstring file = TestOutputPath(L"last-resort-file");
    std::ofstream(std::filesystem::path(file)) << "x";
    const FolderCheck check = CheckFolder(file + L"/clip.mp4", 1);
    REQUIRE(check.refusal == "no_folder");
    CHECK(RefusalOf(check) == FolderRefusal::kBlocked);
    CHECK(FolderRefusalContext(check).size() == 1);
    CHECK(LastResortClipsDirs(1).size() == 1);  // a test's own: never a drive's root
}

}  // namespace ombra::test
