// Folders that refuse a clip, as Windows has them: shares, drive letters, the Videos folder.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/last_resort.h"
#include "ombra/util.h"

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

namespace ombra::test {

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

TEST_CASE("RefusalOf: the reason a folder refused, from the error Windows gave") {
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

}  // namespace ombra::test
