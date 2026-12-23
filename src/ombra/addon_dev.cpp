#include "ombra/addon_dev.h"

#include "ombra/addon_manifest.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr uintmax_t kLinksMaxBytes = 256 * 1024;

std::mutex g_links_mutex;

std::wstring LinksPath() {
    const std::wstring root = AddonDevRoot();
    return root.empty() ? std::wstring() : root + L"\\links.json";
}

struct CopyItem {
    std::wstring rel;  // below the folder, '\' separated
    bool         dir = false;
};

const char* LogTag(AddonFolderSource source) {
    switch (source) {
        case AddonFolderSource::kDeveloper: return "addons: dev:";
        case AddonFolderSource::kInstall:   return "addons: install:";
        case AddonFolderSource::kBundled:   break;
    }
    return "addons: bundled:";
}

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

// Lists `from` (relative paths, folders before what they hold). A developer's folder or a bundled
// one: a linked folder (junction, symlink) is skipped, since it may loop or leave the tree, and a
// linked file is copied from what it points to, as builds that link their output expect. An install
// refuses any link or hard-linked file: the add-on would get to read what it points to. False with `error`
// past the caps, on a broken link, or on a link in an install.
bool ListFolder(const std::wstring& from, const std::wstring& rel, AddonFolderSource source, std::vector<CopyItem>& out,
                uint64_t& bytes, std::string& error) {
    WIN32_FIND_DATAW fd;
    const std::wstring pattern = from + (rel.empty() ? L"" : L"\\" + rel) + L"\\*";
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
        const std::wstring child = rel.empty() ? name : rel + L"\\" + name;
        const bool         dir   = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        // A name surrogate is a link; other reparse points (cloud placeholders) are the files themselves.
        const bool link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(fd.dwReserved0);
        if (install && (link || (!dir && HasOtherNames(from + L"\\" + child)))) {
            error = NarrowUtf8(child) + " is a link to something else: an add-on's folder can only hold its own files";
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
            const HANDLE  target = CreateFileW((from + L"\\" + child).c_str(), FILE_READ_ATTRIBUTES,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                               OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER target_size{};
            const bool    found = target != INVALID_HANDLE_VALUE && GetFileSizeEx(target, &target_size);
            if (target != INVALID_HANDLE_VALUE) CloseHandle(target);
            if (!found) {
                error = NarrowUtf8(child) + " is a link to a file that can't be found";
                ok    = false;
                break;
            }
            size = static_cast<uint64_t>(target_size.QuadPart);
        }
        out.push_back({child, dir});
        bytes += size;
        if (out.size() > kAddonDevCopyMaxFiles || bytes > kAddonDevCopyMaxBytes) {
            error = "the add-on's folder holds more than " + std::to_string(kAddonDevCopyMaxFiles) + " files or " +
                    std::to_string(kAddonDevCopyMaxBytes >> 20) + " MB" +
                    (source == AddonFolderSource::kDeveloper ? ": link the folder your build outputs the add-on to" : "");
            ok = false;
            break;
        }
        if (dir && !ListFolder(from, child, source, out, bytes, error)) {
            ok = false;
            break;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return ok;
}

}  // namespace

std::wstring AddonDevRoot() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : data + L"\\addon-dev";
}

std::wstring AddonDevSlot(const std::string& id) {
    const std::wstring root = AddonDevRoot();
    return root.empty() ? std::wstring() : root + L"\\run\\" + WideFromUtf8(id);
}

std::vector<AddonDevLink> LoadAddonDevLinks() {
    std::lock_guard<std::mutex> lock(g_links_mutex);
    std::vector<AddonDevLink>   out;
    const std::wstring          path = LinksPath();
    std::error_code             ec;
    const uintmax_t             size = path.empty() ? 0 : fs::file_size(path, ec);
    if (path.empty() || ec || size > kLinksMaxBytes) return out;
    std::ifstream     in(fs::path(path), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue         root;
    try {
        root = ParseJson(text);
    } catch (const std::string& e) {
        Log::Warn("addons: %ls is unreadable (%s)", path.c_str(), e.c_str());
        return out;
    }
    const JsonValue* list = root.Find("links");
    if (!list || list->type != JsonValue::Type::Array) return out;
    for (const JsonValue& entry : list->arr) {
        const JsonValue* id     = entry.Find("id");
        const JsonValue* folder = entry.Find("folder");
        if (!id || id->type != JsonValue::Type::String || !ValidAddonId(id->str) || !folder ||
            folder->type != JsonValue::Type::String || folder->str.empty())
            continue;
        out.push_back({id->str, WideFromUtf8(folder->str)});
        if (out.size() == kAddonDevLinksMax) break;
    }
    return out;
}

bool SaveAddonDevLinks(const std::vector<AddonDevLink>& links) {
    std::lock_guard<std::mutex> lock(g_links_mutex);
    const std::wstring          path = LinksPath();
    if (path.empty() || !EnsureParentDir(path)) return false;
    JsonValue list = JsonValue::MakeArray();
    for (const AddonDevLink& l : links) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("id", JsonValue::MakeStr(l.id));
        entry.Set("folder", JsonValue::MakeStr(NarrowUtf8(l.folder)));
        list.arr.push_back(std::move(entry));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("links", std::move(list));
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        WriteJson(out, root);
        out << '\n';
        if (!out) return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        Log::Warn("addons: couldn't save %ls (%lu)", path.c_str(), GetLastError());
        return false;
    }
    return true;
}

bool CopyAddonFolder(const std::wstring& from, const std::wstring& slot, AddonFolderSource source, std::string& error) {
    std::vector<CopyItem> items;
    uint64_t              bytes = 0;
    if (!ListFolder(from, L"", source, items, bytes, error)) return false;

    std::error_code ec;
    fs::create_directories(slot, ec);
    if (!fs::is_directory(slot, ec)) {
        error = "couldn't make the folder the add-on runs from";
        return false;
    }
    // The last run's copy, listed before anything is removed. Nothing in it is a link (linked
    // folders aren't copied, linked files are copied as files), so this stays inside.
    std::vector<fs::path> old_items;
    for (fs::directory_iterator it(slot, ec), end; !ec && it != end; it.increment(ec)) old_items.push_back(it->path());
    if (ec) {
        error = "couldn't read the add-on's last copy";
        Log::Warn("%s can't list %ls (%s)", LogTag(source), slot.c_str(), ec.message().c_str());
        return false;
    }
    for (const fs::path& old : old_items) {
        // A run that just ended may hold its files a moment longer (a tool it started, a scanner).
        std::error_code rm;
        for (int tries = 0; tries < 20; ++tries) {
            if (tries) Sleep(50);
            rm.clear();
            fs::remove_all(old, rm);
            if (!rm) break;
        }
        if (rm) {
            error = "the add-on's last copy is still in use";
            Log::Warn("%s can't clear %ls (%s)", LogTag(source), old.c_str(), rm.message().c_str());
            return false;
        }
    }
    // An install copies a link that appeared since the listing as a link, never what it points to.
    const DWORD copy_flags = source == AddonFolderSource::kInstall ? COPY_FILE_COPY_SYMLINK : 0;
    for (const CopyItem& item : items) {
        const std::wstring src = from + L"\\" + item.rel;
        const std::wstring dst = slot + L"\\" + item.rel;
        // Created here, the copies take the slot's inheritable grants, not the source's ACL.
        const bool ok = item.dir ? (CreateDirectoryW(dst.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
                                 : CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr, nullptr, copy_flags) != 0;
        if (!ok) {
            const DWORD e = GetLastError();
            error = "couldn't copy " + NarrowUtf8(item.rel) +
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
        if (!ListFolder(slot, L"", source, copied, copied_bytes, error)) return false;
    }
    Log::Info("%s copied %zu items (%llu KB) from %ls", LogTag(source), items.size(),
              static_cast<unsigned long long>(bytes >> 10), from.c_str());
    return true;
}

}  // namespace ombra
