#include "ombra/addon_dev.h"
#include "ombra/addon_dev_platform.h"

#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <windows.h>

#include <optional>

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

// Where `h` really is, with every link on the way followed; empty when Windows can't say.
std::wstring RealPath(HANDLE h) {
    std::wstring path(512, L'\0');
    for (int tries = 0; tries < 2; ++tries) {
        const DWORD n = GetFinalPathNameByHandleW(h, path.data(), static_cast<DWORD>(path.size()),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
        if (!n) return {};
        if (n < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(n + 1);
    }
    return {};
}

// A source file kept open while an install copies it, so nothing can take its place in between.
class HeldFile {
public:
    explicit HeldFile(const std::wstring& path)
        // Read access, not only the attributes: without it Windows ignores the sharing mode.
        : h_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {}
    ~HeldFile() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    HeldFile(const HeldFile&)            = delete;
    HeldFile& operator=(const HeldFile&) = delete;

    bool Opened() const { return h_ != INVALID_HANDLE_VALUE; }
    // Whether it is the folder's own file: no link, no second name, and no link on the way to it.
    bool IsOwn(const std::wstring& real_root, const std::wstring& rel) const {
        BY_HANDLE_FILE_INFORMATION info{};
        FILE_ATTRIBUTE_TAG_INFO    tag{};
        if (!GetFileInformationByHandle(h_, &info) || info.nNumberOfLinks > 1 ||
            !GetFileInformationByHandleEx(h_, FileAttributeTagInfo, &tag, sizeof(tag)))
            return false;
        if ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(tag.ReparseTag)) return false;
        const std::wstring real = RealPath(h_);
        // A drive's own root already ends in a backslash.
        const std::wstring own = real_root.ends_with(L'\\') ? real_root + rel : JoinPath(real_root, rel);
        return CompareStringOrdinal(real.c_str(), -1, own.c_str(), -1, TRUE) == CSTR_EQUAL;
    }

    uint64_t Size() const {
        LARGE_INTEGER size{};
        return GetFileSizeEx(h_, &size) ? static_cast<uint64_t>(size.QuadPart) : 0;
    }

private:
    HANDLE h_;
};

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
    const bool   install = source == AddonFolderSource::kInstall;
    std::wstring real_root;
    if (install) {
        const HANDLE root = CreateFileW(from.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (root != INVALID_HANDLE_VALUE) {
            real_root = RealPath(root);
            CloseHandle(root);
        }
        if (real_root.empty()) {
            error = "couldn't read the add-on's folder";
            Log::Warn("%s can't tell where %ls is", LogTag(source), from.c_str());
            return false;
        }
    }
    const auto failed = [&](const CopyItem& item, DWORD e) {
        error = "couldn't copy " + NarrowUtf8(item.rel.native()) +
                (e == ERROR_SHARING_VIOLATION && !install ? " (a build may be writing it)" : "");
        Log::Warn("%s copying %ls failed (%lu)", LogTag(source), JoinPath(from, item.rel.native()).c_str(), e);
        return false;
    };
    uint64_t bytes = 0;  // counted again for an install: a file may have grown since the listing
    for (const CopyItem& item : items) {
        const std::wstring src = JoinPath(from, item.rel.native());
        const std::wstring dst = JoinPath(slot, item.rel.native());
        // Created here, the copies take the slot's inheritable grants, not the source's ACL.
        if (item.dir) {
            if (!CreateDirectoryW(dst.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                return failed(item, GetLastError());
            continue;
        }
        std::optional<HeldFile> held;  // through the copy
        if (install) {
            held.emplace(src);
            if (!held->Opened()) return failed(item, GetLastError());
            if (!held->IsOwn(real_root, item.rel.native())) {  // swapped in since the listing
                error = LinkRefused(item.rel);
                Log::Warn("%s %s", LogTag(source), error.c_str());
                return false;
            }
            bytes += held->Size();
            if (!WithinCaps(items.size(), bytes, source, error)) return false;
        }
        if (!CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr, nullptr, 0)) return failed(item, GetLastError());
    }
    return true;
}

}  // namespace ombra::addon_dev_detail
