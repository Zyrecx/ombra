#include "ombra/addon_dev.h"
#include "ombra/addon_dev_platform.h"

#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <windows.h>

namespace ombra::addon_dev_detail {

namespace {

// Whether the file at `path` (not what it may link to) has other names: a hard link to a file
// elsewhere would hand that file's contents to the add-on.
bool HasOtherNames(const std::wstring& path) {
    const HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;  // the copy then fails on it
    BY_HANDLE_FILE_INFORMATION info{};
    const bool more = GetFileInformationByHandle(h, &info) && info.nNumberOfLinks > 1;
    CloseHandle(h);
    return more;
}

bool ListBelow(const std::wstring& from, const std::wstring& rel, AddonFolderSource source, std::vector<CopyItem>& out,
               uint64_t& bytes, std::string& error) {
    WIN32_FIND_DATAW fd;
    const std::wstring pattern = JoinPath(rel.empty() ? from : JoinPath(from, rel), L"*");
    const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                         FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) {
        error = "couldn't read the add-on's folder";
        Log::Warn("%s can't list %ls (%lu)", LogTag(source), pattern.c_str(), GetLastError());
        return false;
    }
    const bool install = source == AddonFolderSource::kInstall;
    bool       ok      = true;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring child = rel.empty() ? name : JoinPath(rel, name);
        const bool         dir   = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        // A name surrogate is a link; other reparse points (cloud placeholders) are the files themselves.
        const bool link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(fd.dwReserved0);
        if (install && (link || (!dir && HasOtherNames(JoinPath(from, child))))) {
            error = LinkRefused(child);
            ok    = false;
            break;
        }
        if (dir && link) {
            Log::Info("%s not copying %ls: a linked folder", LogTag(source), child.c_str());
            continue;
        }
        uint64_t size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        if (link) {  // the link's own size is 0: count what it points to
            // Opening follows the link; GetFileAttributesExW would describe the link itself.
            const HANDLE  target = CreateFileW(JoinPath(from, child).c_str(), FILE_READ_ATTRIBUTES,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                               OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER target_size{};
            const bool    found = target != INVALID_HANDLE_VALUE && GetFileSizeEx(target, &target_size);
            if (target != INVALID_HANDLE_VALUE) CloseHandle(target);
            if (!found) {
                error = LinkBroken(child);
                ok    = false;
                break;
            }
            size = static_cast<uint64_t>(target_size.QuadPart);
        }
        out.push_back({child, dir});
        bytes += size;
        if (!WithinCaps(out.size(), bytes, source, error) || (dir && !ListBelow(from, child, source, out, bytes, error))) {
            ok = false;
            break;
        }
    } while (FindNextFileW(find, &fd));
    const DWORD ended = GetLastError();  // only says something when the loop ran to its end
    FindClose(find);
    if (ok && ended != ERROR_NO_MORE_FILES) {  // a share that dropped, a drive pulled out
        error = "couldn't read the add-on's folder";
        Log::Warn("%s listing %ls stopped (%lu)", LogTag(source), pattern.c_str(), ended);
        return false;
    }
    return ok;
}

}  // namespace

bool ListFolder(const std::wstring& from, AddonFolderSource source, std::vector<CopyItem>& out, uint64_t& bytes,
                std::string& error) {
    return ListBelow(from, L"", source, out, bytes, error);
}

bool CopyItems(const std::wstring& from, const std::wstring& slot, AddonFolderSource source,
               const std::vector<CopyItem>& items, std::string& error) {
    // An install copies a link that appeared since the listing as a link, never what it points to.
    const DWORD copy_flags = source == AddonFolderSource::kInstall ? COPY_FILE_COPY_SYMLINK : 0;
    for (const CopyItem& item : items) {
        const std::wstring src = JoinPath(from, item.rel.native());
        const std::wstring dst = JoinPath(slot, item.rel.native());
        // Created here, the copies take the slot's inheritable grants, not the source's ACL.
        const bool ok = item.dir ? (CreateDirectoryW(dst.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
                                 : CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr, nullptr, copy_flags) != 0;
        if (!ok) {
            const DWORD e = GetLastError();
            error = "couldn't copy " + NarrowUtf8(item.rel.native()) +
                    (e == ERROR_SHARING_VIOLATION && source == AddonFolderSource::kDeveloper ? " (a build may be writing it)"
                                                                                             : "");
            Log::Warn("%s copying %ls failed (%lu)", LogTag(source), src.c_str(), e);
            return false;
        }
    }
    // A link swapped in since the listing came across as a link: the copy is checked as the source was.
    if (source == AddonFolderSource::kInstall) {
        std::vector<CopyItem> copied;
        uint64_t              copied_bytes = 0;
        return ListFolder(slot, source, copied, copied_bytes, error);
    }
    return true;
}

}  // namespace ombra::addon_dev_detail
